/**
 * @file        tests/unit/ppc/vm/vm_stop_test.cpp
 *
 * @copyright   Copyright (c) 2026 ryancircelli
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/platform/thread.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <new>
#include <thread>

#include "ppc_asm.h"
#include "vm_test_util.h"

using namespace vmtest;
using rex::ppc::vm::kVmExitAddress;
using rex::ppc::vm::Vm;

namespace {

constexpr uint32_t kCode = 0x00010000;
constexpr uint32_t kInner = 0x00018000;
constexpr uint32_t kHostPc = 0x00030000;

void ResetContext(PPCContext& c) {
  std::memset(static_cast<void*>(&c), 0, sizeof(c));
  new (&c) PPCContext();
  c.lr = kVmExitAddress;
}

Vm* g_vm = nullptr;

// A kernel callback: host code that calls back into the VM, which loops until stopped.
void HostCallsLoop(PPCContext& ctx, uint8_t* base) {
  g_vm->Call(ctx, base, kInner);
}

struct Shape {
  const char* name;
  std::function<void(ppcasm::Asm&)> build;
};

}  // namespace

TEST_CASE("A stop request ends every shape of endless guest loop within 200 ms", "[ppc_vm][stop]") {
  const Shape shapes[] = {
      {"b to itself",
       [](ppcasm::Asm& a) {
         a.Label("top");
         a.b("top");
       }},
      {"compare and branch",
       [](ppcasm::Asm& a) {
         a.li(4, 0);
         a.Label("top");
         a.addi(3, 3, 1);
         a.cmpwi(0, 4, 1);
         a.bne(0, "top");
         a.blr();
       }},
      {"bdnz with a huge count",
       [](ppcasm::Asm& a) {
         a.lis(5, 0x7FFF);
         a.mtctr(5);
         a.Label("top");
         a.addi(3, 3, 1);
         a.bdnz("top");
         a.blr();
       }},
      {"bctr to itself",
       [](ppcasm::Asm& a) {
         a.lis(6, kCode >> 16);
         a.ori(6, 6, (kCode & 0xFFFF) + 12);
         a.mtctr(6);
         a.bctr();
       }},
      {"call and return",
       [](ppcasm::Asm& a) {
         a.Label("top");
         a.bl("leaf");
         a.b("top");
         a.Label("leaf");
         a.addi(3, 3, 1);
         a.blr();
       }},
      {"inside a host callback",
       [](ppcasm::Asm& a) {
         a.mflr(20);
         a.bl_abs(kHostPc);
         a.mtlr(20);
         a.blr();
       }},
      {"endless scan loop",
       [](ppcasm::Asm& a) {
         a.lis(3, 2);
         a.Label("top");
         a.lbzu(4, 0, 3);
         a.cmplwi(0, 4, 1);
         a.bne(0, "top");
         a.blr();
       }},
      {"endless pointer chase loop",
       [](ppcasm::Asm& a) {
         a.lis(3, 2);
         a.stw(3, 0, 3);
         a.Label("top");
         a.lwz(3, 0, 3);
         a.cmplwi(0, 3, 0);
         a.bne(0, "top");
         a.blr();
       }},
  };
  for (const Shape& shape : shapes) {
    DYNAMIC_SECTION(shape.name) {
      GuestMemory mem;
      ppcasm::Asm a(kCode);
      shape.build(a);
      a.Place(mem.base);
      ppcasm::Asm inner(kInner);
      inner.Label("top");
      inner.b("top");
      inner.Place(mem.base);

      Vm vm;
      g_vm = &vm;
      vm.RegisterHostFunction(kHostPc, &HostCallsLoop);
      std::atomic<bool> stop{false};
      PPCContext ctx;
      ResetContext(ctx);
      ctx.stop_requested = &stop;

      std::atomic<int> outcome{0};  // 1 returned, 2 ThreadStop
      std::thread guest([&] {
        try {
          vm.Call(ctx, mem.base, kCode);
          outcome = 1;
        } catch (const rex::ThreadStop&) {
          outcome = 2;
        }
      });
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      REQUIRE(outcome.load() == 0);  // still looping
      const auto asked = std::chrono::steady_clock::now();
      stop.store(true, std::memory_order_release);
      guest.join();
      const auto ms =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - asked)
              .count();
      INFO("stopped " << ms << " ms after the request");
      CHECK(outcome.load() == 2);
      CHECK(ms < 200.0);
    }
  }
}

TEST_CASE("A clear stop flag leaves guest loops untouched", "[ppc_vm][stop]") {
  GuestMemory mem;
  ppcasm::Asm a(kCode);
  a.li(3, 0);
  a.li(5, 1000);
  a.mtctr(5);
  a.Label("top");
  a.addi(3, 3, 2);
  a.bdnz("top");
  a.blr();
  a.Place(mem.base);
  Vm vm;
  std::atomic<bool> stop{false};
  PPCContext ctx;
  ResetContext(ctx);
  ctx.stop_requested = &stop;
  REQUIRE(vm.Call(ctx, mem.base, kCode));
  CHECK(ctx.r3.u64 == 2000);
}

TEST_CASE("Entry slots are distinct host functions that report their number", "[ppc_vm]") {
  using namespace rex::ppc::vm;
  static uint32_t seen;
  static PPCContext* seen_ctx;
  static uint8_t* seen_base;
  SetEntrySlotHandler([](PPCContext& c, uint8_t* b, uint32_t slot) {
    seen = slot;
    seen_ctx = &c;
    seen_base = b;
  });
  PPCContext ctx;
  uint8_t base[4];
  for (uint32_t i : {0u, 1u, 0x7FFFu, 0x8000u, 0x1FFFFu, 0x20000u, kEntrySlots - 1}) {
    seen = ~0u;
    EntrySlot(i)(ctx, base);
    CHECK(seen == i);
    CHECK(seen_ctx == &ctx);
    CHECK(seen_base == base);
    CHECK(EntrySlotIndex(EntrySlot(i)) == static_cast<int32_t>(i));
  }
  CHECK(EntrySlot(1) != EntrySlot(0));
  CHECK(EntrySlotIndex(EntrySlot(kEntrySlots)) == -1);
  CHECK(EntrySlotIndex(&HostCallsLoop) == -1);
  SetEntrySlotHandler(nullptr);
}
