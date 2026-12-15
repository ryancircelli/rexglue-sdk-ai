// SPDX-License-Identifier: 0BSD
/**
 * @file        tests/unit/kernel/savepoint_objects_test.cpp
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <semaphore>
#include <span>
#include <thread>

#include <rex/kernel/object/event_object.h>
#include <rex/kernel/object/io_completion_object.h>
#include <rex/kernel/object/mutant_object.h>
#include <rex/kernel/object/notify_listener_object.h>
#include <rex/kernel/object/semaphore_object.h>
#include <rex/kernel/object/symbolic_link_object.h>
#include <rex/kernel/object/timer_object.h>
#include <rex/kernel/object/xam_object.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/savepoint.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/types/thread.h>
#include <rex/platform/thread.h>
#include <rex/memory/virtual_memory.h>
#include <rex/platform/sync.h>

#include "kernel/object_table.h"
#include "kernel/apu.h"
#include "kernel/dispatcher.h"
#include "kernel/kernel_fixture.h"
#include "kernel/title_state.h"
#include "kernel/savepoint/savepoint_internal.h"
#if defined(__APPLE__)
#include "kernel/savepoint/savepoint_internal_mac.h"
#endif
#include "kernel/savepoint/state_stream.h"
#include "temp_folder.h"
#include "test_memory.h"

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <pthread.h>
#include "kernel/savepoint/restored_thread_suspensions_mac.h"
#endif

using namespace rex::kernel;
using rex::kernel::savepoint::Reader;
using rex::kernel::savepoint::Writer;

namespace {

bool Signaled(rex::platform::WaitHandle* handle) {
  return rex::platform::Wait(handle, false, std::chrono::milliseconds(0)) ==
         rex::platform::WaitResult::kSuccess;
}

Writer Save(ObjectTable& table) {
  Writer out;
  REQUIRE(table.SaveState(out).empty());
  return out;
}

void Restore(ObjectTable& table, const Writer& saved) {
  Reader in{saved.bytes};
  REQUIRE(table.RestoreState(in).empty());
  CHECK(in.AtEnd());
}

struct XAMRestoreOrder {
  int old_destroyed = 0;
  bool old_retired = false;
  bool restored_after_retire = false;
};

class RestoreOrderXAM final : public IXAMObject {
 public:
  static constexpr u32 kTag = 0x52535452;
  RestoreOrderXAM(XAMRestoreOrder& order, bool original) : order_(order), original_(original) {}
  ~RestoreOrderXAM() override {
    if (original_) {
      ++order_.old_destroyed;
    }
  }
  u32 GetTag() const override { return kTag; }
  void OnRetire() override {
    if (original_) {
      order_.old_retired = true;
    }
  }
  void OnRestore() override {
    order_.restored_after_retire = order_.old_retired && order_.old_destroyed == 1;
  }

 private:
  XAMRestoreOrder& order_;
  bool original_;
};

#if defined(__APPLE__)
// The contents of a kernel block with nothing in it: no thunks, objects, listeners, audio or XMA.
void PutEmptyKernel(Writer& k) {
  k.Put<u32>(0);   // thunk pools
  k.Block([] {});  // objects
  k.Put<u32>(0);   // notification listeners
  k.Put<u8>(0);    // has_notified_startup
  k.Put<u32>(0);   // signed_in_user_mask
  k.Put<u32>(0);   // audio clients
  k.Put<u8>(0);    // no XMA state
}

// The second region fails at the guest memory restore, before anything can replace the table.
void WritePartialRestore(const std::filesystem::path& path, u32 address, u8 value) {
  u8 uuid[16];
  REQUIRE(savepoint::BuildUuid(uuid));
  Writer file;
  file.Put("REXSP3\0\0", 8);
  file.Put<u32>(savepoint::kVersion);
  file.Put(uuid, 16);
  for (int i = 0; i < 4; ++i) file.Put<u64>(0);
  auto& dispatcher = static_cast<Dispatcher&>(savepoint::State().GetDPCQueue());
  file.Put<u64>(dispatcher.GetDPCListHead());
  file.Put<u64>(0);  // graphics interrupt
  for (int i = 0; i < 4; ++i) file.Put<u32>(0);  // modules and packages
  file.Put<u32>(1);
  file.Str(std::filesystem::path(_dyld_get_image_name(0)).filename().string());
  file.Put(reinterpret_cast<u64>(_dyld_get_image_header(0)));
  file.Put<u32>(0);  // heaps
  file.Put<u32>(2);  // regions
  file.Put<u32>(0);  // virtual memory
  file.Put(address);
  file.Put<u32>(1);
  file.Put<u32>(kMemoryProtectRead | kMemoryProtectWrite);
  file.Put(value);
  file.Put<u32>(0);
  file.Put<u32>(0x7F000000);  // no guest heap at this address
  file.Put<u32>(1);
  file.Put<u32>(0);
  file.Put<u8>(0);
  file.Put<u32>(0);  // graphics state
  file.Put<u32>(0);  // graphics pages
  file.Block([&] { PutEmptyKernel(file); });
  file.Put<u8>(0);  // cache root
  file.Put<u32>(0);  // cache files
  file.Put<u32>(0);  // threads
  file.Put<u32>(0);  // guest variable backups
  file.Put<u32>(0x21444E45);
  REQUIRE(std::ofstream(path, std::ios::binary)
              .write(reinterpret_cast<const char*>(file.bytes.data()), file.bytes.size()));
}

class ReceiveCompletionXAM final : public IXAMObject {
 public:
  ReceiveCompletionXAM(u8& guest_byte, u8& observed)
      : guest_byte_(guest_byte), observed_(observed) {}
  u32 GetTag() const override { return 0; }
  void OnRetire() override {
    observed_ = guest_byte_;
    guest_byte_ = 0xBB;
  }

 private:
  u8& guest_byte_;
  u8& observed_;
};

std::binary_semaphore callback_entered(0);
std::binary_semaphore release_callback(0);
std::atomic<bool> block_next_callback{false};

void BlockSavepointAudioCallback(PPCContext&, u8*) {
  if (!block_next_callback.exchange(false)) return;
  callback_entered.release();
  release_callback.acquire();
}
#endif

}  // namespace

#if defined(__APPLE__)
REX_TEST_CASE("Rewind retires pending XAM completions before copying guest memory",
              "[kernel][savepoint][review]") {
  rex::test::KernelFixture fixture;
  rex::test::TempFolder folder("rex_savepoint_receive_");
  const auto path = folder.path / "receive.sp";
  auto& memory = savepoint::Memory();
  const u32 address = memory.SystemHeapAlloc(0x4000, 0x4000);
  REQUIRE(address);
  auto& target = *memory.TranslateVirtual<u8*>(address);
  target = 0xAA;
  u8 observed = 0;
  auto& table = savepoint::Table();
  const auto handle = table.AddXAMObject(std::make_unique<ReceiveCompletionXAM>(target, observed),
                                         AddOptions{});
  REQUIRE(handle);
  const rex::ScopeGuard close([&] { (void)table.Close(*handle); });
  WritePartialRestore(path, address, 0xCC);

  CHECK_FALSE(savepoint::LoadFile(path.string(), false));
  CHECK(observed == 0xAA);
  CHECK(target == 0xCC);
}

REX_TEST_CASE("A busy audio callback aborts save and fresh restore before capture or mutation",
              "[kernel][savepoint][apu][review]") {
  rex::test::KernelFixture fixture;
  rex::test::TempFolder folder("rex_savepoint_busy_apu_");
  auto& state = savepoint::State();
  REQUIRE(state.AttachSystems(nullptr, nullptr, nullptr, nullptr, &fixture.GetAudio(), {}));
  auto* apu = state.GetAPU();
  REQUIRE(apu);
  const u32 callback = state.GetFunctionDispatcher()->AllocateThunk(&BlockSavepointAudioCallback, 0);
  REQUIRE(callback);
  block_next_callback = true;
  REQUIRE(apu->RegisterClient(callback, 0));
  const rex::ScopeGuard unblock([] { release_callback.release(); });
  REQUIRE(callback_entered.try_acquire_for(std::chrono::seconds(3)));

  const auto output = folder.path / "busy.sp";
  CHECK(savepoint::WriteFile(output.string(), 0) ==
        "error busy (the audio worker stayed in a game callback; try again)");
  CHECK_FALSE(std::filesystem::exists(output));

  auto& memory = savepoint::Memory();
  const u32 address = memory.SystemHeapAlloc(0x4000, 0x4000);
  REQUIRE(address);
  auto& target = *memory.TranslateVirtual<u8*>(address);
  target = 0xAA;
  WritePartialRestore(output, address, 0xCC);
  CHECK_FALSE(savepoint::LoadAtLaunch(output.string()));
  CHECK(target == 0xAA);
  CHECK_FALSE(apu->IsPaused());
}

REX_TEST_CASE("Aborting a restore releases every acquired Mach suspension",
              "[kernel][savepoint][review]") {
  std::binary_semaphore entered(0);
  std::binary_semaphore release(0);
  mach_port_t port = MACH_PORT_NULL;
  auto worker = rex::platform::Spawn("Restore suspension test", [&](const std::stop_token&) {
    port = mach_thread_self();
    entered.release();
    release.acquire();
  });
  const rex::ScopeGuard unblock([&] { release.release(); });
  REQUIRE(entered.try_acquire_for(std::chrono::seconds(3)));
  const auto suspend_count = [&] {
    thread_basic_info_data_t info{};
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    REQUIRE(thread_info(port, THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&info),
                        &count) == KERN_SUCCESS);
    return info.suspend_count;
  };
  const auto original = suspend_count();
  const rex::ScopeGuard remove_test_suspend([&] {
    if (suspend_count() > original) thread_resume(port);
    mach_port_deallocate(mach_task_self(), port);
  });
  {
    savepoint::RestoredThreadSuspensions suspensions(2);
    REQUIRE(suspensions.Suspend(port));
    CHECK(suspend_count() == original + 1);
    CHECK_FALSE(suspensions.Suspend(MACH_PORT_NULL));
  }
  CHECK(suspend_count() == original);
}

REX_TEST_CASE("Capture reports the handle of a guest-suspended thread",
              "[kernel][savepoint]") {
  using rex::test::Caller;
  rex::test::KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& caller) {
    std::binary_semaphore entered(0);
    std::binary_semaphore release(0);
    const u32 handle = caller.Spawn([&](Caller&) {
      entered.release();
      release.acquire();
    });
    const rex::ScopeGuard close([&] { caller.Kernel("NtClose", {handle}); });
    rex::ScopeGuard unblock([&] { release.release(); });
    REQUIRE(entered.try_acquire_for(std::chrono::seconds(3)));
    REQUIRE(caller.Kernel("NtSuspendThread", {handle, 0}) == X_STATUS_SUCCESS);

    const auto capture = savepoint::CaptureInProcess();
    CHECK_FALSE(capture.ok);
    CHECK(capture.error == std::format("busy (guest thread {:08X} is suspended; try again)", handle));

    const u32 previous_count = caller.Alloc(4);
    CHECK(caller.Kernel("NtResumeThread", {handle, previous_count}) == X_STATUS_SUCCESS);
    CHECK(caller.Load32(previous_count) == 1);
    unblock.Reset();
    CHECK(caller.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, caller.AllocQuad(-30000000)}) ==
          X_STATUS_SUCCESS);
  });
}

REX_TEST_CASE("Capture reaches analysis with a guest thread created suspended",
              "[kernel][savepoint]") {
  using rex::test::Caller;
  rex::test::KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& caller) {
    const u32 handle_ptr = caller.Alloc(4);
    const u32 body = Caller::RegisterBody([](Caller&) {});
    REQUIRE(caller.Kernel("ExCreateThread",
                          {handle_ptr, 0x10000, 0, 0, Caller::start_thunk, body, kXCreateSuspended}) ==
            X_STATUS_SUCCESS);
    const u32 handle = caller.Load32(handle_ptr);
    const rex::ScopeGuard close([&] { caller.Kernel("NtClose", {handle}); });

    const auto capture = savepoint::CaptureInProcess([] { return "analysis reached"; });
    CHECK(capture.error == "analysis reached");

    const u32 previous_count = caller.Alloc(4);
    CHECK(caller.Kernel("NtResumeThread", {handle, previous_count}) == X_STATUS_SUCCESS);
    CHECK(caller.Load32(previous_count) == 1);
    CHECK(caller.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, caller.AllocQuad(-30000000)}) ==
          X_STATUS_SUCCESS);
  });
}

REX_TEST_CASE("A thread waiting in its own suspend is saved and adopts its count when loaded",
              "[kernel][savepoint]") {
  using rex::test::Caller;
  rex::test::KernelFixture fixture;
  fixture.RunOnGuestThread([&fixture](Caller& caller) {
    // Runs the body's NtSuspendThread(self) after `go`; out receives the previous count.
    auto run = [&](bool adopt, bool resume_first) {
      std::binary_semaphore go(0);
      std::atomic<u32> self{0};
      const u32 out = caller.Alloc(4);
      caller.Store32(out, 0xDEAD);
      const u32 handle = caller.Spawn([&](Caller& t) {
        go.acquire();
        t.Kernel("NtSuspendThread", {self.load(), out});
      });
      const rex::ScopeGuard close([&] { caller.Kernel("NtClose", {handle}); });
      self = handle;
      auto pin = fixture.GetRuntime().GetThreadRegistry().FindByHandle(handle);
      REQUIRE(pin);
      if (adopt) {  // what a load leaves: the saved X_KTHREAD already counts the suspend
        pin->GetGuestObject<X_KTHREAD>()->suspend_count = 1;
        pin->AdoptSelfSuspend();
      }
      const u32 previous_count = caller.Alloc(4);
      if (resume_first) {
        CHECK(caller.Kernel("NtResumeThread", {handle, previous_count}) == X_STATUS_SUCCESS);
        CHECK(caller.Load32(previous_count) == 1);
      }
      go.release();
      if (!resume_first) {
        for (int i = 0; i < 3000 && !pin->IsSelfSuspendWaiting(); ++i) {
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        INFO("count " << pin->GetSuspendCount() << " out " << std::hex << caller.Load32(out)
                      << " running " << pin->IsRunning() << " exiting " << pin->IsExiting());
        REQUIRE(pin->IsSelfSuspendWaiting());
        CHECK(pin->GetSuspendCount() == 1);
        const auto capture = savepoint::CaptureInProcess([] { return "analysis reached"; });
        CHECK(capture.error == "analysis reached");
        CHECK(caller.Kernel("NtResumeThread", {handle, previous_count}) == X_STATUS_SUCCESS);
        CHECK(caller.Load32(previous_count) == 1);
      }
      CHECK(caller.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, caller.AllocQuad(-30000000)}) ==
            X_STATUS_SUCCESS);
      CHECK(caller.Load32(out) == 0);
      CHECK(pin->GetSuspendCount() == 0);
    };
    run(false, false);
    run(true, false);
    run(true, true);  // a resume before the thread is back in its suspend is not lost
  });
}
#endif

REX_TEST_CASE("Save point state stream reads back and stops at the end",
              "[kernel][savepoint]") {
  Writer out;
  out.Put<u32>(7);
  out.Str("name");
  out.Block([&] { out.Put<u64>(9); });
  Reader in{out.bytes};
  CHECK(in.Get<u32>() == 7);
  CHECK(in.Str() == "name");
  Reader block = in.Block();
  CHECK(block.Get<u64>() == 9);
  CHECK(block.AtEnd());
  CHECK(in.AtEnd());
  CHECK(in.Get<u32>() == 0);
  CHECK_FALSE(in.ok);
}

REX_TEST_CASE("Save point header check reports missing and malformed files", "[kernel][savepoint]") {
#if defined(__APPLE__)
  rex::test::TempFolder folder("rex_savepoint_check_");
  const auto missing = folder.path / "missing.sp";
  CHECK(savepoint::Check(missing.string()) == "no file");

  const auto malformed = folder.path / "malformed.sp";
  {
    std::ofstream out(malformed, std::ios::binary);
    out << "not a save point";
  }
  CHECK(savepoint::Check(malformed.string()) == "not a save point file");
#else
  CHECK(savepoint::Check("unavailable.sp") == "save points are not in this engine build");
#endif
}

REX_TEST_CASE("A save point cut or padded after its header is refused before the title stops",
              "[kernel][savepoint][review]") {
#if defined(__APPLE__)
  rex::test::TempFolder folder("rex_savepoint_cut_");
  u8 uuid[16];
  REQUIRE(savepoint::BuildUuid(uuid));
  Writer file;
  file.Put("REXSP3\0\0", 8);
  file.Put<u32>(savepoint::kVersion);  // format version
  file.Put(uuid, 16);
  for (int i = 0; i < 6; ++i) file.Put<u64>(0);  // head
  for (int i = 0; i < 4; ++i) file.Put<u32>(0);  // executable, kernel and user modules, packages
  file.Put<u32>(1);                                // one native image
  file.Str("unit_tests");
  file.Put<u64>(0x100000000);
  const size_t prefix = file.bytes.size();
  file.Put<u32>(0);  // heaps
  file.Put<u32>(0);  // regions
  file.Put<u32>(0);  // graphics state
  file.Put<u32>(0);  // graphics pages
  file.Block([&] { PutEmptyKernel(file); });
  file.Put<u8>(0);    // no cache root
  file.Put<u32>(0);   // cache files
  file.Put<u32>(0);   // threads
  file.Put<u32>(0);  // guest variable backups
  file.Put<u32>(0x21444E45);  // END!
  const auto check = [&](const char* name, std::span<const u8> bytes) {
    const auto path = folder.path / name;
    std::ofstream(path, std::ios::binary)
        .write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    return savepoint::Check(path.string());
  };
  const std::span<const u8> whole{file.bytes};
  CHECK(check("whole.sp", whole) == "");
  CHECK(check("prefix.sp", whole.first(prefix)) == "the file is damaged (heaps)");
  CHECK(check("no-end.sp", whole.first(whole.size() - 4)) == "the file is damaged (state)");
  CHECK(check("no-kernel.sp", whole.first(prefix + 18)) == "the file is damaged (state)");
  std::vector<u8> padded(file.bytes);
  padded.push_back(0);
  CHECK(check("padded.sp", padded) == "the file is damaged (state)");
#endif
}

REX_TEST_CASE("A save point of any other format version is refused",
              "[kernel][savepoint]") {
#if defined(__APPLE__)
  rex::test::TempFolder folder("rex_savepoint_version_reject_");
  u8 uuid[16];
  REQUIRE(savepoint::BuildUuid(uuid));
  Writer file;
  file.Put("REXSP3\0\0", 8);
  file.Put<u32>(savepoint::kVersion - 1);
  file.Put(uuid, 16);
  const auto path = folder.path / "other_version.sp";
  REQUIRE(std::ofstream(path, std::ios::binary)
              .write(reinterpret_cast<const char*>(file.bytes.data()),
                     std::streamsize(file.bytes.size())));
  CHECK(savepoint::Check(path.string()) ==
        std::format("saved in another format (version {}, this build reads {})",
                    savepoint::kVersion - 1, savepoint::kVersion));
  CHECK_FALSE(savepoint::LoadFile(path.string(), false));
#endif
}

REX_TEST_CASE("Save point Check refuses a missing XEX without stopping the title",
              "[kernel][savepoint][review]") {
#if defined(__APPLE__)
  rex::test::KernelFixture title([](const auto& root) {
    std::ofstream(root / "child.xex") << "child module";
  });
  rex::test::TempFolder folder("rex_savepoint_missing_xex_");
  u8 uuid[16];
  REQUIRE(savepoint::BuildUuid(uuid));
  Writer file;
  file.Put("REXSP3\0\0", 8);
  file.Put<u32>(savepoint::kVersion);
  file.Put(uuid, 16);
  for (int i = 0; i < 6; ++i) file.Put<u64>(0);
  file.Put<u32>(0);  // executable
  file.Put<u32>(0);  // kernel modules
  file.Put<u32>(1);  // user modules
  file.Put<u32>(0x100);
  file.Str("game:\\child.xex");
  file.Put<u32>(0);  // content packages
  file.Put<u32>(1);
  file.Str("unit_tests");
  file.Put<u64>(0x100000000);
  for (int i = 0; i < 4; ++i) file.Put<u32>(0);  // heaps, regions, graphics
  file.Block([&] { PutEmptyKernel(file); });
  file.Put<u8>(0);    // no cache root
  file.Put<u32>(0);   // cache files
  file.Put<u32>(0);   // threads
  file.Put<u32>(0);  // guest variable backups
  file.Put<u32>(0x21444E45);
  const auto checkpoint = folder.path / "checkpoint.sp";
  std::ofstream(checkpoint, std::ios::binary)
      .write(reinterpret_cast<const char*>(file.bytes.data()), std::streamsize(file.bytes.size()));
  REQUIRE(savepoint::Check(checkpoint.string()).empty());
  REQUIRE(std::filesystem::remove(title.GetRoot() / "child.xex"));

  CHECK(savepoint::Check(checkpoint.string()) == "saved module is unavailable: game:\\child.xex");
  bool guest_ran = false;
  title.RunOnGuestThread([&](auto&) { guest_ran = true; });
  CHECK(guest_ran);
#endif
}

REX_TEST_CASE("Save point preflight refuses missing dylib, native image, and invalid XMA sizes before mutating title",
              "[kernel][savepoint][review]") {
#if defined(__APPLE__)
  rex::test::KernelFixture title([](const auto& root) {
    std::ofstream(root / "child.xex") << "child module";
  });
  rex::test::TempFolder folder("rex_savepoint_preflight_");
  u8 uuid[16];
  REQUIRE(savepoint::BuildUuid(uuid));

  auto& memory = savepoint::Memory();
  const u32 guard_addr = memory.SystemHeapAlloc(0x4000, 0x4000);
  REQUIRE(guard_addr);
  auto& guard_byte = *memory.TranslateVirtual<u8*>(guard_addr);
  guard_byte = 0x5A;

  const auto main_image = std::filesystem::path(_dyld_get_image_name(0)).filename().string();
  auto& dispatcher = static_cast<Dispatcher&>(savepoint::State().GetDPCQueue());

  auto write_sp = [&](const std::filesystem::path& path, const std::string& user_module,
                      const std::string& native_image, const std::function<void(Writer&)>& write_kernel) {
    Writer file;
    file.Put("REXSP3\0\0", 8);
    file.Put<u32>(savepoint::kVersion);
    file.Put(uuid, 16);
    for (int i = 0; i < 4; ++i) file.Put<u64>(0);
    file.Put<u64>(dispatcher.GetDPCListHead());
    file.Put<u64>(0);
    file.Put<u32>(0);  // executable
    file.Put<u32>(0);  // kernel modules
    if (user_module.empty()) {
      file.Put<u32>(0);
    } else {
      file.Put<u32>(1);
      file.Put<u32>(0x100);
      file.Str(user_module);
    }
    file.Put<u32>(0);  // content packages
    file.Put<u32>(1);  // native images
    file.Str(native_image);
    file.Put<u64>(0x100000000);
    file.Put<u32>(0);  // heaps
    file.Put<u32>(1);  // one region that would mutate guard_byte if preflight failed to stop load
    file.Put<u32>(0);
    file.Put(guard_addr);
    file.Put<u32>(1);
    file.Put<u32>(kMemoryProtectRead | kMemoryProtectWrite);
    file.Put<u8>(0xEE);
    file.Put<u32>(0);  // gfx_state
    file.Put<u32>(0);  // gfx_pages
    file.Block([&] {
      write_kernel ? write_kernel(file) : PutEmptyKernel(file);
    });
    file.Put<u8>(0);   // no cache root
    file.Put<u32>(0);  // cache files
    file.Put<u32>(0);  // threads
    file.Put<u32>(0);  // guest variable backups
    file.Put<u32>(0x21444E45);
    REQUIRE(std::ofstream(path, std::ios::binary)
                .write(reinterpret_cast<const char*>(file.bytes.data()),
                       std::streamsize(file.bytes.size())));
  };

  // 1. Existing XEX whose registered recompiled dylib is missing.
  savepoint::State().GetModuleRegistry().RegisterRecompiledModule(
      "child.xex", "child.xex", "rex_missing_preflight_test_module");
  const auto missing_dylib = folder.path / "missing_dylib.sp";
  write_sp(missing_dylib, "game:\\child.xex", main_image, nullptr);
  const std::string dylib_check = savepoint::Check(missing_dylib.string());
  CHECK(dylib_check.find("requires unavailable recompiled library") != std::string::npos);
  bool stop_called = false;
  std::string refused;
  CHECK_FALSE(savepoint::LoadFile(
      missing_dylib.string(), false, nullptr,
      [&] {
        stop_called = true;
        return std::string{};
      },
      &refused));
  CHECK_FALSE(stop_called);
  CHECK(refused == dylib_check);
  CHECK(guard_byte == 0x5A);

  // 2. Unavailable native image name.
  const auto missing_image = folder.path / "missing_image.sp";
  write_sp(missing_image, "", "libnonexistent_native_image.dylib", nullptr);
  CHECK(savepoint::Check(missing_image.string()) ==
        "saved native image is unavailable: libnonexistent_native_image.dylib");
  refused.clear();
  CHECK_FALSE(savepoint::LoadFile(
      missing_image.string(), false, nullptr,
      [&] {
        stop_called = true;
        return std::string{};
      },
      &refused));
  CHECK_FALSE(stop_called);
  CHECK(refused == "saved native image is unavailable: libnonexistent_native_image.dylib");
  CHECK(guard_byte == 0x5A);

  // 3. Intact outer file with invalid nested XMA state sizes inside the kernel block.
  const auto bad_xma = folder.path / "bad_xma.sp";
  write_sp(bad_xma, "", main_image, [](Writer& k) {
    k.Put<u32>(0);      // thunk pools
    k.Block([] {});     // objects
    k.Put<u32>(0);      // listeners
    k.Put<u8>(0);       // has_notified_startup
    k.Put<u32>(0);      // signed_in_user_mask
    k.Put<u32>(0);      // audio clients
    k.Put<u8>(1);       // has_xma = true
    k.Put<u32>(99999);  // invalid XMA register count
    k.Put<u32>(0);      // invalid bitmap count
    k.Put<u32>(0);      // invalid context count
  });
  CHECK(savepoint::Check(bad_xma.string()) == "the file has invalid XMA state sizes");
  refused.clear();
  CHECK_FALSE(savepoint::LoadFile(
      bad_xma.string(), false, nullptr,
      [&] {
        stop_called = true;
        return std::string{};
      },
      &refused));
  CHECK_FALSE(stop_called);
  CHECK(refused == "the file has invalid XMA state sizes");
  CHECK(guard_byte == 0x5A);

  bool guest_ran = false;
  title.RunOnGuestThread([&](auto&) { guest_ran = true; });
  CHECK(guest_ran);
#endif
}

REX_TEST_CASE("A blocked save point analysis resumes parked threads before returning",
              "[kernel][savepoint]") {
#if defined(__APPLE__)
  std::mutex host_lock;
  host_lock.lock();
  const auto start = std::chrono::steady_clock::now();
  const std::string error = savepoint::RunAnalysisWhileParked(
      [&] {
        std::lock_guard lock(host_lock);
        return std::string{};
      },
      [&] { host_lock.unlock(); }, std::chrono::milliseconds(20));
  const auto elapsed = std::chrono::steady_clock::now() - start;
  CHECK(error.starts_with("busy (save-point analysis held threads parked"));
  CHECK(elapsed < std::chrono::seconds(1));
  CHECK(host_lock.try_lock());
  host_lock.unlock();
#endif
}

REX_TEST_CASE("A timed-out save point analysis is told to stop before the threads resume",
              "[kernel][savepoint]") {
#if defined(__APPLE__)
  bool abandoned_at_resume = false;
  bool analysis_saw_abort = false;
  const std::string error = savepoint::RunAnalysisWhileParked(
      [&] {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::chrono::steady_clock::now() < until) {
          if (savepoint::AnalysisAbandoned()) {
            analysis_saw_abort = true;
            break;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return std::string{};
      },
      [&] { abandoned_at_resume = savepoint::AnalysisAbandoned(); }, std::chrono::milliseconds(20));
  CHECK(error.starts_with("busy (save-point analysis held threads parked"));
  CHECK(abandoned_at_resume);
  CHECK(analysis_saw_abort);
#endif
}

REX_TEST_CASE("A VdSwap park that is held cannot expire between the check and the hold",
              "[kernel][savepoint]") {
#if defined(__APPLE__)
  savepoint::RequestVdSwapSafePoint(std::chrono::milliseconds(50));
  std::thread render([] { savepoint::VdSwapSafePoint(X_HANDLE(0x1234)); });
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (!savepoint::IsAtVdSwapSafePoint(X_HANDLE(0x1234)) &&
         std::chrono::steady_clock::now() < until) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  const bool held = savepoint::TryHoldVdSwapSafePoint();
  std::this_thread::sleep_for(std::chrono::milliseconds(150));  // past the 50 ms bound
  CHECK(held);
  CHECK(savepoint::IsAtVdSwapSafePoint(X_HANDLE(0x1234)));
  savepoint::ReleaseVdSwapSafePoint();
  render.join();
  CHECK_FALSE(savepoint::IsAtVdSwapSafePoint(X_HANDLE(0x1234)));
#endif
}

REX_TEST_CASE("A save point request cancelled after the unlocked check is not picked up",
              "[kernel][savepoint]") {
#if defined(__APPLE__)
  int op = 0;
  std::string path;
  u64 request = 0;
  // No Control request is pending (or Control timed out and cancelled it): nothing to run.
  CHECK_FALSE(savepoint::TakeRequest(1, op, path, request));
#endif
}

REX_TEST_CASE("Save point file paths under the user root follow a cloned root",
              "[kernel][savepoint]") {
  const auto base = std::filesystem::temp_directory_path() / "rex-savepoint-rooted-path-test";
  const auto root_a = base / "run-a" / "user";
  const auto root_b = base / "run-b" / "user";
  const auto content_path = root_a / "content" / "slot.dat";

  Writer saved;
  rex::kernel::savepoint::PutRootedPath(saved, root_a, content_path);
  Reader input{saved.bytes};
  const auto restored = rex::kernel::savepoint::GetRootedPath(input, root_b);
  CHECK(input.AtEnd());
  CHECK(restored == std::filesystem::absolute(root_b / "content" / "slot.dat").lexically_normal());

  const auto external_path = base / "shared" / "outside.dat";
  Writer external_saved;
  rex::kernel::savepoint::PutRootedPath(external_saved, root_a, external_path);
  Reader external_input{external_saved.bytes};
  CHECK(rex::kernel::savepoint::GetRootedPath(external_input, root_b) ==
        std::filesystem::absolute(external_path).lexically_normal());
  CHECK(external_input.AtEnd());

  // Open files carry guest paths; the loading run must get them back unchanged.
  const std::filesystem::path guest_path = R"(\Device\Content\7\dlc4_load_zm.ipak)";
  Writer guest_saved;
  rex::kernel::savepoint::PutRootedPath(guest_saved, root_a, guest_path);
  Reader guest_input{guest_saved.bytes};
  CHECK(rex::kernel::savepoint::GetRootedPath(guest_input, root_b) == guest_path);
  CHECK(guest_input.AtEnd());
}

REX_TEST_CASE("Save point captures readable bytes in reserved virtual pages without committing them",
              "[kernel][savepoint]") {
  auto& memory = rex::test::GetTestMemory();
  auto* heap = memory.LookupHeap(0x80000000);
  REQUIRE(heap);
  const u32 page_size = heap->GetPageSize();
  if (page_size < rex::memory::GetPageSize()) {
    SUCCEED("This heap uses smaller guest pages than the host page size");
    return;
  }

  u32 address = 0;
  REQUIRE(heap->Alloc(page_size, page_size, rex::kernel::kMemoryAllocationReserve,
                      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false,
                      &address));
  auto* page = memory.GetVirtualMembase() + address;
  REQUIRE(rex::memory::Protect(page, page_size, rex::memory::PageAccess::kReadWrite));
  page[0] = 0xA5;
  page[page_size - 1] = 0x5A;

  std::vector<rex::kernel::savepoint::Region> regions;
  rex::kernel::savepoint::CollectRegions(heap, 0, memory.GetVirtualMembase(), regions);
  const auto captured = std::ranges::find_if(regions, [address](const auto& region) {
    return region.space == 2 && region.base == address;
  });
  REQUIRE(captured != regions.end());
  CHECK(captured->data.size() == page_size);
  CHECK(captured->data.front() == 0xA5);
  CHECK(captured->data.back() == 0x5A);
  HeapAllocation info{};
  REQUIRE(heap->QueryRegionInfo(address, &info));
  CHECK((info.state & rex::kernel::kMemoryAllocationReserve) != 0);
  CHECK((info.state & rex::kernel::kMemoryAllocationCommit) == 0);
  REQUIRE(heap->Release(address));
}

REX_TEST_CASE("Save point restores writable cache partitions under a cloned user root",
              "[kernel][savepoint]") {
  rex::test::TempFolder folder("rex_savepoint_cache_");
  const auto root_a = folder.path / "run-a";
  const auto root_b = folder.path / "run-b";
  std::filesystem::create_directories(root_a / "cache" / "files" / "session");
  std::filesystem::create_directories(root_a / "cache" / "cache0");
  std::filesystem::create_directories(root_b / "cache" / "files");
  std::filesystem::create_directories(root_b / "cache" / "cache0");
  std::filesystem::create_directories(root_b / "cache" / "shaders");
  {
    std::ofstream(root_a / "cache" / "files" / "session" / "index.bin") << "cached-data";
    std::ofstream(root_a / "cache" / "cache0" / "partition.dat") << "partition-data";
    std::ofstream(root_b / "cache" / "files" / "stale.bin") << "stale";
    std::ofstream(root_b / "cache" / "shaders" / "keep.bin") << "shader";
  }

  std::vector<rex::kernel::savepoint::CacheFile> files;
  REQUIRE(rex::kernel::savepoint::CaptureCacheFiles(root_a, files).empty());
  REQUIRE(files.size() == 2);
  REQUIRE(rex::kernel::savepoint::RestoreCacheFiles(root_b, true, files));
  CHECK(std::filesystem::exists(root_b / "cache" / "files" / "session" / "index.bin"));
  CHECK(std::filesystem::exists(root_b / "cache" / "cache0" / "partition.dat"));
  CHECK_FALSE(std::filesystem::exists(root_b / "cache" / "files" / "stale.bin"));
  CHECK(std::filesystem::exists(root_b / "cache" / "shaders" / "keep.bin"));

  rex::kernel::savepoint::CacheFile traversal;
  traversal.relative_path = "cache/../escape";
  traversal.data = {'x'};
  CHECK_FALSE(rex::kernel::savepoint::RestoreCacheFiles(root_b, true, {traversal}));
}

REX_TEST_CASE("Save point cache restore stages atomically and rolls back on failure",
              "[kernel][savepoint][review]") {
#if defined(__APPLE__)
  auto read_text = [](const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  };
  auto has_temp_cache_dirs = [](const std::filesystem::path& root) {
    for (const auto& entry : std::filesystem::directory_iterator(root)) {
      const std::string entry_name = entry.path().filename().string();
      if (entry_name.starts_with(".cache-stage-") || entry_name.starts_with(".cache-backup-")) {
        return true;
      }
    }
    return false;
  };

  // 1. Symlink at cache root is refused without deleting the symlink.
  {
    rex::test::TempFolder folder("rex_savepoint_cache_symlink_");
    const auto real_target = folder.path / "real_cache";
    const auto user_root = folder.path / "user";
    std::filesystem::create_directories(real_target / "files");
    std::filesystem::create_directories(user_root);
    std::ofstream(real_target / "files" / "keep.bin") << "symlink-target";
    std::filesystem::create_directory_symlink(real_target, user_root / "cache");

    rex::kernel::savepoint::CacheFile incoming{"cache/files/new.bin", {'n', 'e', 'w'}};
    CHECK_FALSE(rex::kernel::savepoint::RestoreCacheFiles(user_root, true, {incoming}));
    CHECK(std::filesystem::is_symlink(std::filesystem::symlink_status(user_root / "cache")));
    CHECK(read_text(real_target / "files" / "keep.bin") == "symlink-target");
    CHECK_FALSE(has_temp_cache_dirs(user_root));
  }

  // 2. Mid-staging failure (file/directory path collision) preserves original cache untouched.
  {
    rex::test::TempFolder folder("rex_savepoint_cache_collision_");
    const auto user_root = folder.path / "user";
    std::filesystem::create_directories(user_root / "cache" / "files");
    std::filesystem::create_directories(user_root / "cache" / "cache0");
    std::filesystem::create_directories(user_root / "cache" / "shaders");
    std::ofstream(user_root / "cache" / "files" / "orig.bin") << "orig-files";
    std::ofstream(user_root / "cache" / "cache0" / "orig0.bin") << "orig-cache0";
    std::ofstream(user_root / "cache" / "shaders" / "keep.bin") << "orig-shader";

    rex::kernel::savepoint::CacheFile file_node{"cache/files/collide", {'a'}};
    rex::kernel::savepoint::CacheFile dir_child{"cache/files/collide/nested.bin", {'b'}};
    CHECK_FALSE(
        rex::kernel::savepoint::RestoreCacheFiles(user_root, true, {file_node, dir_child}));
    CHECK(read_text(user_root / "cache" / "files" / "orig.bin") == "orig-files");
    CHECK(read_text(user_root / "cache" / "cache0" / "orig0.bin") == "orig-cache0");
    CHECK(read_text(user_root / "cache" / "shaders" / "keep.bin") == "orig-shader");
    CHECK_FALSE(std::filesystem::exists(user_root / "cache" / "files" / "collide"));
    CHECK_FALSE(has_temp_cache_dirs(user_root));
  }

  // 3. A failed LoadFile after cache activation rolls back the writable cache to its prior state.
  {
    rex::test::KernelFixture title;
    const auto user_root = savepoint::State().GetUserDataRoot();
    REQUIRE_FALSE(user_root.empty());
    std::filesystem::create_directories(user_root / "cache" / "files");
    std::filesystem::create_directories(user_root / "cache" / "cache0");
    std::filesystem::create_directories(user_root / "cache" / "shaders");
    std::ofstream(user_root / "cache" / "files" / "original.bin") << "original-content";
    std::ofstream(user_root / "cache" / "cache0" / "slot.dat") << "original-slot";
    std::ofstream(user_root / "cache" / "shaders" / "keep.bin") << "shader-content";

    rex::test::TempFolder folder("rex_savepoint_cache_rollback_");
    const auto sp_path = folder.path / "late_fail.sp";
    u8 uuid[16];
    REQUIRE(savepoint::BuildUuid(uuid));
    const auto main_image = std::filesystem::path(_dyld_get_image_name(0)).filename().string();
    auto& dispatcher = static_cast<Dispatcher&>(savepoint::State().GetDPCQueue());

    Writer file;
    file.Put("REXSP3\0\0", 8);
    file.Put<u32>(savepoint::kVersion);
    file.Put(uuid, 16);
    for (int i = 0; i < 4; ++i) file.Put<u64>(0);
    file.Put<u64>(dispatcher.GetDPCListHead());
    file.Put<u64>(0);
    for (int i = 0; i < 4; ++i) file.Put<u32>(0);  // modules and packages
    file.Put<u32>(1);
    file.Str(main_image);
    file.Put(reinterpret_cast<u64>(_dyld_get_image_header(0)));
    file.Put<u32>(0);  // heaps
    file.Put<u32>(0);  // regions
    file.Put<u32>(0);  // gfx_state
    file.Put<u32>(0);  // gfx_pages
    // Kernel block passes preflight, then fails after cache staging when resolving the invalid
    // thunk offset inside the main image.
    file.Block([&] {
      file.Put<u32>(1);           // 1 thunk pool
      file.Put<u32>(0x82000000);  // code_base
      file.Put<u32>(0x82000004);  // next_thunk_address
      file.Put<u32>(0);           // free_thunks
      file.Put<u32>(1);           // 1 thunk
      file.Put<u32>(0x82000000);  // addr
      file.Str(main_image);
      file.Put<u64>(0xFFFFFFFFFFFFFFF0ull);  // impossible offset -> FuncFromFile fails
      file.Block([] {});          // objects
      file.Put<u32>(0);           // listeners
      file.Put<u8>(0);            // has_notified_startup
      file.Put<u32>(0);           // signed_in_user_mask
      file.Put<u32>(0);           // audio clients
      file.Put<u8>(0);            // has_xma = false
    });
    file.Put<u8>(1);   // has_cache_root = true
    file.Put<u32>(1);  // 1 incoming cache file
    file.Str("cache/files/incoming.bin");
    const std::string incoming_payload = "incoming-content";
    file.Put<u32>(u32(incoming_payload.size()));
    file.Put(incoming_payload.data(), incoming_payload.size());
    file.Put<u32>(0);  // threads
    file.Put<u32>(0);  // guest variable backups
    file.Put<u32>(0x21444E45);
    REQUIRE(std::ofstream(sp_path, std::ios::binary)
                .write(reinterpret_cast<const char*>(file.bytes.data()),
                       std::streamsize(file.bytes.size())));

    REQUIRE(savepoint::Check(sp_path.string()).empty());
    CHECK_FALSE(savepoint::LoadFile(sp_path.string(), false));

    CHECK(read_text(user_root / "cache" / "files" / "original.bin") == "original-content");
    CHECK(read_text(user_root / "cache" / "cache0" / "slot.dat") == "original-slot");
    CHECK(read_text(user_root / "cache" / "shaders" / "keep.bin") == "shader-content");
    CHECK_FALSE(std::filesystem::exists(user_root / "cache" / "files" / "incoming.bin"));
    CHECK_FALSE(has_temp_cache_dirs(user_root));
  }

  // 4. Rollback preserves backup_dir_ when rename fails, and startup recovery restores it.
  {
    rex::test::TempFolder folder("rex_savepoint_cache_recover_");
    const auto user_root = folder.path / "user";
    std::filesystem::create_directories(user_root / "cache" / "files");
    std::filesystem::create_directories(user_root / "cache" / "cache0");
    std::ofstream(user_root / "cache" / "files" / "precious.bin") << "precious-files";
    std::ofstream(user_root / "cache" / "cache0" / "precious0.bin") << "precious-cache0";

    savepoint::CacheRestoreTransaction txn;
    savepoint::CacheFile incoming{"cache/files/incoming.bin", {'n', 'e', 'w'}};
    REQUIRE(txn.StageAndActivate(user_root, true, {incoming}));
    const auto backup_dir = txn.backup_dir();
    REQUIRE_FALSE(backup_dir.empty());
    REQUIRE(std::filesystem::is_directory(backup_dir));

    // Block rename(backup_part, live_part) by removing write permission on backup_dir.
    std::filesystem::permissions(
        backup_dir,
        std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec,
        std::filesystem::perm_options::replace);
    const bool rolled_back = txn.Rollback();
    // Restore permissions immediately so cleanup/recovery can access backup_dir.
    std::filesystem::permissions(
        backup_dir,
        std::filesystem::perms::owner_all,
        std::filesystem::perm_options::replace);

    CHECK_FALSE(rolled_back);
    CHECK(std::filesystem::is_directory(backup_dir));
    CHECK(read_text(backup_dir / "files" / "precious.bin") == "precious-files");
    CHECK(read_text(backup_dir / "cache0" / "precious0.bin") == "precious-cache0");
    CHECK_FALSE(std::filesystem::exists(user_root / "cache" / "files"));
    CHECK_FALSE(std::filesystem::exists(user_root / "cache" / "cache0"));

    // Startup recovery restores the missing live partitions from .cache-backup-* and cleans up.
    CHECK(savepoint::RecoverInterruptedCacheRestore(user_root));
    CHECK(read_text(user_root / "cache" / "files" / "precious.bin") == "precious-files");
    CHECK(read_text(user_root / "cache" / "cache0" / "precious0.bin") == "precious-cache0");
    CHECK_FALSE(std::filesystem::exists(backup_dir));
    CHECK_FALSE(has_temp_cache_dirs(user_root));
  }
#endif
}

REX_TEST_CASE("Save point restores every table-owned object type at its handles and names",
              "[kernel][savepoint]") {
  ObjectTable table(nullptr);
  const X_HANDLE manual = *table.Emplace<EventObject>(AddOptions{"Manual", {}}, true, true);
  const X_HANDLE autoreset = *table.Emplace<EventObject>(AddOptions{}, false, true);
  const X_HANDLE sem = *table.Emplace<SemaphoreObject>(AddOptions{"Sem", {}}, 3, 5);
  const X_HANDLE mutant = *table.Emplace<MutantObject>(AddOptions{}, false, 0x8000'1000u);
  const X_HANDLE timer = *table.Emplace<TimerObject>(AddOptions{}, 0u);
  const X_HANDLE link = *table.Emplace<SymbolicLinkObject>(AddOptions{}, "\\??\\D:", "\\Device\\Cdrom0");
  const X_HANDLE port = *table.Emplace<IOCompletionObject>(AddOptions{});
  const X_HANDLE listener = *table.Emplace<NotifyListenerObject>(AddOptions{}, 0x5ull, 2u);
  std::get<IOCompletionObject>(table.Get(port).GetData()).notifications.push({1, 2, 3, 4});
  table.Get<IOCompletionObject>(port)->notification_semaphore->Release(1, nullptr);
  table.Get<NotifyListenerObject>(listener)->Enqueue(0x11, 0x22);
  table.Get<TimerObject>(timer)->timer->SetOnceAfter(rex::HundredNanoseconds(0));
  // The timer queue fires a due timer on its own thread.
  REQUIRE(rex::platform::Wait(table.Get<TimerObject>(timer)->timer.get(), false,
                              std::chrono::seconds(2)) == rex::platform::WaitResult::kSuccess);
  const X_HANDLE dup = *table.Duplicate(sem);

  const Writer saved = Save(table);
  // Change everything, then restore over it.
  REQUIRE(ToXStatus(table.Close(manual)) == X_STATUS_SUCCESS);
  REQUIRE(Signaled(table.Get<EventObject>(autoreset)->event.get()));
  table.Get<SemaphoreObject>(sem)->semaphore->Release(2, nullptr);
  const X_HANDLE extra = *table.Emplace<EventObject>(AddOptions{"Extra", {}}, true, false);
  Restore(table, saved);

  CHECK(Signaled(table.Get<EventObject>(manual)->event.get()));
  CHECK(Signaled(table.Get<EventObject>(autoreset)->event.get()));
  auto semaphore = table.Get<SemaphoreObject>(sem);
  REQUIRE(semaphore);
  CHECK(&*semaphore == &*table.Get<SemaphoreObject>(dup));
  int previous = -1;
  semaphore->semaphore->Release(1, &previous);
  CHECK(previous == 3);
  CHECK(semaphore->maximum_count == 5);
  CHECK(table.Get<MutantObject>(mutant)->guest_mutant == 0x8000'1000u);
  CHECK(rex::platform::Wait(table.Get<TimerObject>(timer)->timer.get(), false,
                            std::chrono::seconds(2)) == rex::platform::WaitResult::kSuccess);
  CHECK(table.Get<SymbolicLinkObject>(link)->target == "\\Device\\Cdrom0");
  auto io = table.Get<IOCompletionObject>(port);
  REQUIRE(io->notifications.size() == 1);
  CHECK(io->notifications.front().num_bytes == 4);
  CHECK(Signaled(io->notification_semaphore.get()));
  auto notify = table.Get<NotifyListenerObject>(listener);
  CHECK(notify->mask == 0x5);
  REQUIRE(notify->notifications.size() == 1);
  CHECK(notify->notifications[0].second == 0x22);
  CHECK(Signaled(notify->wait_handle.get()));
  CHECK_FALSE(table.Get(extra));
  CHECK(ToXStatus(table.OpenByName("Extra")) == X_STATUS_OBJECT_NAME_NOT_FOUND);
  CHECK(table.OpenByName("manual").has_value());
}

REX_TEST_CASE("Save point captures a million semaphore permits in under 10 ms",
              "[kernel][savepoint]") {
  ObjectTable table(nullptr);
  constexpr int kCount = 1'000'000;
  constexpr int kLimit = kCount + 1;
  const X_HANDLE sem = *table.Emplace<SemaphoreObject>(AddOptions{}, kCount, kLimit);
  Writer saved;
  const auto start = std::chrono::steady_clock::now();
  const auto error = table.SaveState(saved);
  const auto elapsed = std::chrono::steady_clock::now() - start;
  INFO(std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count() << " us");
  REQUIRE(error.empty());
  CHECK(elapsed < std::chrono::milliseconds(10));

  // Check the live count independently of the query used by the writer.
  int previous = -1;
  REQUIRE(table.Get<SemaphoreObject>(sem)->Release(1, &previous));
  CHECK(previous == kCount);

  ObjectTable restored(nullptr);
  Restore(restored, saved);
  REQUIRE(restored.Get<SemaphoreObject>(sem)->Release(1, &previous));
  CHECK(previous == kCount);

  // A semaphore at its limit must also be captured without probing a permit.
  const auto full = Save(table);
  ObjectTable restored_full(nullptr);
  Restore(restored_full, full);
  const auto semaphore = restored_full.Get<SemaphoreObject>(sem);
  REQUIRE(semaphore);
  CHECK_FALSE(semaphore->Release(1, nullptr));
  REQUIRE(Signaled(semaphore->semaphore.get()));
  REQUIRE(semaphore->Release(1, &previous));
  CHECK(previous == kCount);
}

REX_TEST_CASE("Save point restore over a slot holding another object, held pins stay valid",
              "[kernel][savepoint]") {
  ObjectTable table(nullptr);
  const X_HANDLE handle = *table.Emplace<EventObject>(AddOptions{}, true, false);
  const Writer saved = Save(table);
  REQUIRE(ToXStatus(table.Close(handle)) == X_STATUS_SUCCESS);
  const X_HANDLE reused = *table.Emplace<SemaphoreObject>(AddOptions{}, 1, 1);
  REQUIRE(reused == handle);
  auto held = table.Get<SemaphoreObject>(reused);
  for (int i = 0; i < 3; ++i) {
    Restore(table, saved);
    CHECK(table.Get(handle).GetType() == ObjectType::kEvent);
  }
  // The pin from before the restores still holds the retired semaphore alive.
  CHECK(held->maximum_count == 1);
  CHECK(Signaled(held->semaphore.get()));
}

REX_TEST_CASE("Save point restore keeps an object by identity when its handle changed",
              "[kernel][savepoint]") {
  ObjectTable donor(nullptr);
  const auto saved_handle = donor.Emplace<XAMObject>(AddOptions{"module identity", {}}, std::unique_ptr<IXAMObject>{});
  REQUIRE(saved_handle);
  ObjectTable::StateHooks hooks;
  hooks.save = [](KernelObject& object, Writer& out) {
    out.Str(object.name);
    return true;
  };
  Writer saved;
  REQUIRE(donor.SaveState(saved, hooks).empty());

  ObjectTable live(nullptr);
  const auto occupied = live.Emplace<EventObject>(AddOptions{}, true, false);
  REQUIRE(occupied);
  REQUIRE(*occupied == *saved_handle);
  const auto live_handle = live.Emplace<XAMObject>(AddOptions{}, std::unique_ptr<IXAMObject>{});
  REQUIRE(live_handle);
  REQUIRE(*live_handle != *saved_handle);
  auto kept = live.Get(*live_handle);
  hooks.keep = [&](ObjectType type, Reader& in) -> KernelObject* {
    if (type != ObjectType::kXAM || in.Str() != "module identity") {
      in.ok = false;
      return nullptr;
    }
    return &kept.GetKernelObject();
  };

  Reader in{saved.bytes};
  REQUIRE(live.RestoreState(in, hooks).empty());
  auto restored = live.Get(*saved_handle);
  REQUIRE(restored);
  CHECK(&restored.GetKernelObject() == &kept.GetKernelObject());
  CHECK_FALSE(live.Get(*live_handle));
}

REX_TEST_CASE("Save point restore splits live aliases into distinct saved objects",
              "[kernel][savepoint]") {
  ObjectTable donor(nullptr);
  const auto first = donor.Emplace<EventObject>(AddOptions{}, true, false);
  const auto second = donor.Emplace<EventObject>(AddOptions{}, true, true);
  REQUIRE(first);
  REQUIRE(second);
  const Writer saved = Save(donor);

  ObjectTable live(nullptr);
  const auto original = live.Emplace<EventObject>(AddOptions{}, true, false);
  REQUIRE(original);
  const auto alias = live.Duplicate(*original);
  REQUIRE(alias);
  REQUIRE(*original == *first);
  REQUIRE(*alias == *second);

  Restore(live, saved);
  auto restored_first = live.Get<EventObject>(*first);
  auto restored_second = live.Get<EventObject>(*second);
  REQUIRE(restored_first);
  REQUIRE(restored_second);
  CHECK(&*restored_first != &*restored_second);
  CHECK_FALSE(Signaled(restored_first->event.get()));
  CHECK(Signaled(restored_second->event.get()));
}

REX_TEST_CASE("Rewind rebuilds wait objects while retired objects remain pinned",
              "[kernel][savepoint]") {
  ObjectTable table(nullptr);
  const auto handle = table.Emplace<EventObject>(AddOptions{}, false, false);
  REQUIRE(handle);
  auto old = table.Get<EventObject>(*handle);
  REQUIRE(old);
  const Writer saved = Save(table);

  Reader in{saved.bytes};
  REQUIRE(table.RestoreState(in, {}, /*reuse_owned=*/false).empty());
  auto restored = table.Get<EventObject>(*handle);
  REQUIRE(restored);
  CHECK(&*old != &*restored);
  old->event->Set();
  CHECK_FALSE(Signaled(restored->event.get()));
  restored->event->Set();
  CHECK(Signaled(restored->event.get()));
}

REX_TEST_CASE("Save point restore sets a live object of the same type in place",
              "[kernel][savepoint]") {
  ObjectTable table(nullptr);
  const X_HANDLE event = *table.Emplace<EventObject>(AddOptions{}, true, true);
  const X_HANDLE semaphore = *table.Emplace<SemaphoreObject>(AddOptions{}, 2, 4);
  const Writer saved = Save(table);
  // A waiter holds the host handles; the restore must signal those, not a replacement.
  auto held_event = table.Get<EventObject>(event);
  auto held_semaphore = table.Get<SemaphoreObject>(semaphore);
  held_event->event->Reset();
  REQUIRE(Signaled(held_semaphore->semaphore.get()));
  Restore(table, saved);
  CHECK(&*table.Get<EventObject>(event) == &*held_event);
  CHECK(Signaled(held_event->event.get()));
  int count = 0;
  while (Signaled(held_semaphore->semaphore.get())) {
    ++count;
  }
  CHECK(count == 2);
}

REX_TEST_CASE("Save point restore leaves the table unchanged on a damaged state",
              "[kernel][savepoint]") {
  ObjectTable table(nullptr);
  const X_HANDLE handle = *table.Emplace<EventObject>(AddOptions{"Keep", {}}, true, false);
  Writer saved = Save(table);
  saved.bytes.resize(saved.bytes.size() - 3);
  Reader in{saved.bytes};
  CHECK_FALSE(table.RestoreState(in).empty());
  CHECK(table.Get<EventObject>(handle));
  CHECK(table.OpenByName("Keep").has_value());
}

REX_TEST_CASE("Save point restores XAM objects after retiring the old table",
              "[kernel][savepoint]") {
  ObjectTable table(nullptr);
  XAMRestoreOrder order;
  REQUIRE(table.AddXAMObject(std::make_unique<RestoreOrderXAM>(order, true), {}).has_value());
  ObjectTable::StateHooks hooks;
  hooks.save = [](KernelObject&, Writer& out) {
    out.Put<u32>(1);
    return true;
  };
  hooks.restore = [&order](ObjectType type, Reader& in) -> std::unique_ptr<KernelObject> {
    if (type != ObjectType::kXAM || in.Get<u32>() != 1) {
      return nullptr;
    }
    return MakeObject<RestoreOrderXAM>(order, false);
  };
  Writer saved;
  REQUIRE(table.SaveState(saved, hooks).empty());
  Reader in{saved.bytes};
  REQUIRE(table.RestoreState(in, hooks).empty());
  CHECK(order.old_destroyed == 1);
  CHECK(order.restored_after_retire);
}

REX_TEST_CASE("Save point restore keeps a live object whose handles are all closed",
              "[kernel][savepoint]") {
  ObjectTable table(nullptr);
  const X_HANDLE handle =
      *table.Emplace<XAMObject>(AddOptions{{}, ObjectBlock{0x1000}}, std::unique_ptr<IXAMObject>{});
  auto pin = table.GetByAddress(0x1000);
  REQUIRE(table.Reference(pin));
  REQUIRE(ToXStatus(table.Close(handle)) == X_STATUS_SUCCESS);
  KernelObject* live = &pin.GetKernelObject();
  ObjectTable::StateHooks hooks;
  hooks.save = [](KernelObject&, Writer&) { return true; };
  Writer saved;
  REQUIRE(table.SaveState(saved, hooks).empty());
  Reader in{saved.bytes};
  REQUIRE(table.RestoreState(in, hooks).empty());
  CHECK(&table.GetByAddress(0x1000).GetKernelObject() == live);
}

REX_TEST_CASE("A timer pinned by the old title is disarmed when rewind replaces it",
              "[kernel][savepoint][review]") {
  rex::test::KernelFixture fixture;
  auto& runtime = fixture.GetRuntime();
  auto* memory = StateOf(runtime).GetAddressSpace();
  ObjectTable table(nullptr);
  const auto handle = table.Emplace<TimerObject>(AddOptions{}, 0u);
  REQUIRE(handle);
  const Writer saved = Save(table);
  auto old = table.Get<TimerObject>(*handle);
  REQUIRE(old);
  const u32 address = memory->SystemHeapAlloc(sizeof(X_KTIMER));
  REQUIRE(address);
  REQUIRE(old->SetDPC(runtime, address, -100'000'000, 100, 0) == X_STATUS_SUCCESS);
  REQUIRE(old->NextExpiry());
  Reader in{saved.bytes};
  REQUIRE(table.RestoreState(in, {}, /*reuse_owned=*/false).empty());
  CHECK_FALSE(old->NextExpiry());
}

#if defined(__APPLE__)
REX_TEST_CASE("ThreadBlockedKind enum wire values and GetRec validation", "[kernel][savepoint]") {
  using savepoint::ThreadBlockedKind;
  CHECK(static_cast<u32>(ThreadBlockedKind::kRunning) == 0);
  CHECK(static_cast<u32>(ThreadBlockedKind::kImportBl) == 1);
  CHECK(static_cast<u32>(ThreadBlockedKind::kNativeWait) == 2);
  CHECK(static_cast<u32>(ThreadBlockedKind::kUnstarted) == 3);
  CHECK(static_cast<u32>(ThreadBlockedKind::kImportEntry) == 4);
  CHECK(static_cast<u32>(ThreadBlockedKind::kGuestPoll) == 5);
  CHECK(static_cast<u32>(ThreadBlockedKind::kVmImport) == 6);
  CHECK(savepoint::IsValidThreadBlockedKind(0));
  CHECK(savepoint::IsValidThreadBlockedKind(5));
  CHECK(savepoint::IsValidThreadBlockedKind(6));
  CHECK_FALSE(savepoint::IsValidThreadBlockedKind(7));
  CHECK_FALSE(savepoint::IsValidThreadBlockedKind(0xFFFFFFFFu));

  // Unstarted thread round-trip through PutRec / GetRec.
  savepoint::ThreadRec unstarted;
  unstarted.handle = 0x80000100u;
  unstarted.thread_id = 42;
  unstarted.blocked = ThreadBlockedKind::kUnstarted;
  Writer out;
  savepoint::PutRec(out, unstarted);
  Reader in{out.bytes};
  const savepoint::ThreadRec decoded = savepoint::GetRec(in);
  CHECK(in.ok);
  CHECK(in.AtEnd());
  CHECK(decoded.handle == unstarted.handle);
  CHECK(decoded.thread_id == unstarted.thread_id);
  CHECK(decoded.blocked == ThreadBlockedKind::kUnstarted);

  // Invalid blocked enum value is rejected cleanly.
  Writer bad;
  bad.Put<u32>(0x80000101u);
  bad.Put<u32>(43u);
  bad.Put<u32>(99u);  // out-of-range ThreadBlockedKind
  Reader bad_in{bad.bytes};
  (void)savepoint::GetRec(bad_in);
  CHECK_FALSE(bad_in.ok);
}

REX_TEST_CASE("VM thread marks: registry by Mach port, and what a capture accepts",
              "[kernel][savepoint][vm]") {
  using savepoint::ThreadBlockedKind;
  using savepoint::VmThreadMark;

  // A thread's mark is found by its port while it lives, and gone once it ends.
  std::mutex m;
  std::condition_variable cv;
  bool registered = false, finish = false;
  u32 port = 0;
  VmThreadMark* seen = nullptr;
  std::thread worker([&] {
    VmThreadMark& mark = savepoint::CurrentVmThreadMark();
    CHECK(&mark == &savepoint::CurrentVmThreadMark());
    mark.depth = 1;
    // Not a guest thread: the park point never holds it, even while a capture asks.
    savepoint::RequestVmPark();
    savepoint::VmParkPoint(mark);
    savepoint::ReleaseVmPark();
    CHECK(mark.parked == 0);
    std::unique_lock lock(m);
    port = pthread_mach_thread_np(pthread_self());
    seen = &mark;
    registered = true;
    cv.notify_all();
    cv.wait(lock, [&] { return finish; });
  });
  {
    std::unique_lock lock(m);
    cv.wait(lock, [&] { return registered; });
  }
  VmThreadMark* found = nullptr;
  REQUIRE(savepoint::FindVmThreadMark(port, found));
  CHECK(found == seen);
  // A thread in guest code that the save does not keep holds the capture back; one it keeps does not.
  CHECK(savepoint::VmEngineThreadInGuestCode({}).starts_with("engine thread"));
  CHECK(savepoint::VmEngineThreadInGuestCode({port}).empty());
  {
    std::lock_guard lock(m);
    finish = true;
  }
  cv.notify_all();
  worker.join();
  REQUIRE(savepoint::FindVmThreadMark(port, found));
  CHECK(found == nullptr);

  // The analysis: only an import at the first VM level that has not run yet (or waits) is saved.
  PPCContext ctx{};
  ctx.r3.u64 = 0x1234;
  arm_thread_state64_t gp{};
  arm_neon_state64_t neon{};
  neon.__fpcr = 0x00C00000;  // round toward zero: guest FPSCR rounding lives in the host FPCR
  // A pc whose previous word is no svc: a running thread, not a wait.
  arm_thread_state64_set_pc_fptr(gp, reinterpret_cast<void*>(&savepoint::RequestVmPark));
  const mach_port_t self = pthread_mach_thread_np(pthread_self());
  VmThreadMark mark;
  auto analyze = [&](savepoint::ThreadRec& rec) {
    return savepoint::AnalyzeVmThread(0, self, gp, neon, mark, &ctx, rec);
  };
  savepoint::ThreadRec rec;
  CHECK(analyze(rec) == "not running guest code in the VM");
  mark.depth = 2;
  mark.import_pc = 0x82000100;
  CHECK(analyze(rec).starts_with("in guest code a host call entered"));
  mark.depth = 1;
  mark.import_pc = 0;
  CHECK(analyze(rec) == "running guest code in the VM");
  mark.import_pc = 0x82000100;
  mark.return_pc = 0x82345678;
  CHECK(analyze(rec).starts_with("VM import 82000100 in transit"));
  mark.parked = 1;
  REQUIRE(analyze(rec).empty());
  CHECK(rec.blocked == ThreadBlockedKind::kVmImport);
  CHECK(rec.gp.__x[2] == 0x82000100);
  CHECK(rec.gp.__x[3] == 0x82345678);
  CHECK(rec.neon.__fpcr == 0x00C00000);
  CHECK(rec.ctx == reinterpret_cast<u64>(&ctx));
  REQUIRE(rec.ctx_bytes.size() == sizeof(PPCContext));
  CHECK(std::memcmp(rec.ctx_bytes.data(), &ctx, sizeof(PPCContext)) == 0);

  // The record goes through the file format unchanged.
  rec.handle = 0x80000200u;
  rec.thread_id = 7;
  Writer out;
  savepoint::PutRec(out, rec);
  Reader in{out.bytes};
  const savepoint::ThreadRec decoded = savepoint::GetRec(in);
  REQUIRE(in.ok);
  CHECK(in.AtEnd());
  CHECK(decoded.blocked == ThreadBlockedKind::kVmImport);
  CHECK(decoded.gp.__x[2] == 0x82000100);
  CHECK(decoded.gp.__x[3] == 0x82345678);
  CHECK(decoded.neon.__fpcr == 0x00C00000);
  CHECK(decoded.ctx_bytes == rec.ctx_bytes);
}

REX_TEST_CASE("Save point file tail: guest variable backups parse, damaged tails are refused",
              "[kernel][savepoint]") {
  rex::test::TempFolder folder("rex_savepoint_tail_");
  u8 uuid[16];
  REQUIRE(savepoint::BuildUuid(uuid));

  auto build_base = [&](bool empty_kernel = false) {
    Writer file;
    file.Put("REXSP3\0\0", 8);
    file.Put<u32>(savepoint::kVersion);
    file.Put(uuid, 16);
    for (int i = 0; i < 6; ++i) file.Put<u64>(0);  // head
    for (int i = 0; i < 4; ++i) file.Put<u32>(0);  // modules/packages
    file.Put<u32>(1);                              // one native image
    file.Str("unit_tests");
    file.Put<u64>(0x100000000);
    file.Put<u32>(0);    // heaps
    file.Put<u32>(0);    // regions
    file.Put<u32>(0);    // graphics state
    file.Put<u32>(0);    // graphics pages
    file.Block([&] {
      if (!empty_kernel) PutEmptyKernel(file);
    });
    file.Put<u8>(0);     // no cache root
    file.Put<u32>(0);    // cache files
    file.Put<u32>(0);    // threads
    return file;
  };
  auto put_variable = [](Writer& file, std::string_view game_value, std::string_view applied) {
    file.Str("fov");
    file.Put<u32>(0x82001000u);
    file.Str(game_value);
    file.Str(applied);
  };

  auto check_file = [&](const char* name, const Writer& file) {
    const auto path = folder.path / name;
    std::ofstream(path, std::ios::binary)
        .write(reinterpret_cast<const char*>(file.bytes.data()),
               std::streamsize(file.bytes.size()));
    return savepoint::Check(path.string());
  };

  {
    Writer file = build_base();
    file.Put<u32>(0);
    file.Put<u32>(savepoint::kEnd);
    CHECK(check_file("no_variables.sp", file).empty());
  }
  {
    Writer file = build_base();
    file.Put<u32>(1);
    put_variable(file, std::string_view("\x42\x82\x00\x00", 4), std::string_view("\x42\xb4\x00\x00", 4));
    file.Put<u32>(savepoint::kEnd);
    CHECK(check_file("one_variable.sp", file).empty());
  }
  {
    Writer file = build_base();
    file.Put<u32>(1);
    put_variable(file, "abc", "def");  // only 1- or 4-byte values are saved
    file.Put<u32>(savepoint::kEnd);
    CHECK(check_file("bad_variable.sp", file) == "the file has an invalid guest variable backup");
  }
  {
    Writer file = build_base();
    file.Put<u32>(5000);
    CHECK(check_file("too_many.sp", file) == "the file has too many guest variable backups");
  }
  {
    Writer file = build_base();
    file.Put<u32>(2);  // claims two, holds one
    put_variable(file, "\x01", "\x02");
    CHECK(check_file("cut_variables.sp", file) == "the file is damaged (state)");
  }
  {
    Writer file = build_base();
    file.Put<u32>(0);
    file.Put<u32>(savepoint::kEnd);
    file.Put<u32>(0);  // anything after the end marker
    CHECK(check_file("trailing.sp", file) == "the file is damaged (state)");
  }
  {
    Writer file = build_base(/*empty_kernel=*/true);
    file.Put<u32>(0);
    file.Put<u32>(savepoint::kEnd);
    CHECK(check_file("empty_kernel.sp", file) == "the file is damaged (thunks)");
  }
}

REX_TEST_CASE("A rewind restarts swap pacing: swaps the old timeline left unrun do not stall VdSwap",
              "[kernel][savepoint]") {
  using namespace std::chrono_literals;
  rex::SwapFencePacer pacer;
  // No command processor: nothing to pace, and a restart must not turn pacing on.
  savepoint::RestartSwapPacing(pacer);
  CHECK_FALSE(pacer.active());

  // The old timeline: a swap issued and kicked, the GPU waiting for vsync, then the rewind
  // replaced the ring before the GPU ran it. It can never complete.
  pacer.OnCommandProcessorStart();
  pacer.NoteSwapIssued();
  pacer.OnWritePointerUpdated();
  pacer.WaitForVblankTick(0ms);
  const auto t0 = std::chrono::steady_clock::now();
  CHECK(pacer.WaitBeforeSwap(20ms));  // before the fix every later VdSwap waited this long
  CHECK(std::chrono::steady_clock::now() - t0 >= 15ms);

  savepoint::RestartSwapPacing(pacer);
  CHECK(pacer.active());
  CHECK(pacer.issued_swaps() == 0);
  CHECK(pacer.completed_swaps() == 0);
  // The restored title's next swaps pass straight through until its own are in flight.
  const auto t1 = std::chrono::steady_clock::now();
  CHECK_FALSE(pacer.WaitBeforeSwap(1000ms));
  pacer.NoteSwapIssued();
  pacer.OnWritePointerUpdated();
  CHECK_FALSE(pacer.WaitBeforeSwap(1000ms));  // no vsync wait has been seen since the restart
  CHECK(std::chrono::steady_clock::now() - t1 < 500ms);
}
#endif
