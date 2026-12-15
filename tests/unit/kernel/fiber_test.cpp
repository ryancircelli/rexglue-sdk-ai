/**
 * @file        tests/unit/kernel/fiber_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include <rex/platform/lock_order.h>
#include <rex/platform/thread.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/object/kernel_thread.h>

#include "kernel_fixture.h"
#include "kernel/dispatcher.h"
#include "kernel/guest_stack.h"
#include "kernel/title_state.h"

extern "C" void rexshim_ConvertThreadToFiber(PPCContext& ctx, rex::u8* base);
extern "C" void rexshim_ConvertFiberToThread(PPCContext& ctx, rex::u8* base);
extern "C" void rexshim_CreateFiber(PPCContext& ctx, rex::u8* base);
extern "C" void rexshim_DeleteFiber(PPCContext& ctx, rex::u8* base);
extern "C" void rexshim_SwitchToFiber(PPCContext& ctx, rex::u8* base);

using rex::u32;
using rex::u64;
using rex::u8;
using rex::test::Caller;
using rex::test::KernelFixture;

namespace {

std::atomic<int> g_violations{0};

void CountViolation(rex::platform::LockRank, rex::platform::LockRank) {
  ++g_violations;
}

constexpr PPCRegister PPCContext::* kGPRs[] = {
    &PPCContext::r14, &PPCContext::r15, &PPCContext::r16, &PPCContext::r17, &PPCContext::r18,
    &PPCContext::r19, &PPCContext::r20, &PPCContext::r21, &PPCContext::r22, &PPCContext::r23,
    &PPCContext::r24, &PPCContext::r25, &PPCContext::r26, &PPCContext::r27, &PPCContext::r28,
    &PPCContext::r29, &PPCContext::r30, &PPCContext::r31};

constexpr PPCRegister PPCContext::* kFPRs[] = {
    &PPCContext::f14, &PPCContext::f15, &PPCContext::f16, &PPCContext::f17, &PPCContext::f18,
    &PPCContext::f19, &PPCContext::f20, &PPCContext::f21, &PPCContext::f22, &PPCContext::f23,
    &PPCContext::f24, &PPCContext::f25, &PPCContext::f26, &PPCContext::f27, &PPCContext::f28,
    &PPCContext::f29, &PPCContext::f30, &PPCContext::f31};

constexpr PPCVRegister PPCContext::* kVRs[] = {&PPCContext::v14, &PPCContext::v31, &PPCContext::v64,
                                               &PPCContext::v95, &PPCContext::v127};

u32 g_main_fiber = 0;
std::atomic<u32> g_fiber_kthread{0};

void Fill(PPCContext& ctx, u64 gpr, rex::f64 fpr, u8 vr) {
  for (const auto reg : kGPRs) {
    (ctx.*reg).u64 = gpr;
  }
  for (const auto reg : kFPRs) {
    (ctx.*reg).f64 = fpr;
  }
  for (const auto reg : kVRs) {
    std::memset(&(ctx.*reg), vr, sizeof(PPCVRegister));
  }
}

void FiberBody(PPCContext& ctx, u8* base) {
  g_fiber_kthread = Caller(ctx, base, rex::kernel::GetCurrent()).Load32(ctx.r13.u32 + 0x100);
  Fill(ctx, 0xBAD, -1.0, 0xEE);
  ctx.SetCR(0x12345678);
  ctx.lr = 0x8200BEEF;
  ctx.fpscr.StoreToHost(rex::ppc::kRoundUp);
  ctx.r3.u64 = g_main_fiber;
  rexshim_SwitchToFiber(ctx, base);
}

}  // namespace

REX_TEST_CASE("fibers: a switch away and back keeps the nonvolatile state", "[kernel][fibers]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    PPCContext& ctx = c.GetContext();
    auto* memory = StateOf(c.GetRuntime()).GetAddressSpace();
    u8* base = memory->GetVirtualMembase();
    ctx.r3.u64 = 0;
    rexshim_ConvertThreadToFiber(ctx, base);
    g_main_fiber = ctx.r3.u32;
    CHECKED_ELSE(g_main_fiber != 0) {
      FAIL_CHECK("the check above failed");
      return;
    }

    const u32 body = StateOf(c.GetRuntime()).GetFunctionDispatcher()->AllocateThunk(&FiberBody, 0);
    CHECKED_ELSE(body != 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 used = memory->GetTitlePages();
    ctx.r3.u64 = 0;
    ctx.r4.u64 = body;
    ctx.r5.u64 = 0;
    rexshim_CreateFiber(ctx, base);
    const u32 fiber = ctx.r3.u32;
    CHECKED_ELSE(fiber != 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECK(memory->GetTitlePages() == used + 16);

    Fill(ctx, 0x1234, 3.25, 0x5A);
    ctx.SetCR(0x89ABCDEF);
    ctx.lr = 0x82001234;
    ctx.fpscr.StoreToHost(rex::ppc::kRoundDown);
    ctx.r3.u64 = fiber;
    rexshim_SwitchToFiber(ctx, base);

    for (const auto reg : kGPRs) {
      CHECK((ctx.*reg).u64 == 0x1234);
    }
    for (const auto reg : kFPRs) {
      CHECK((ctx.*reg).f64 == 3.25);
    }
    for (const auto reg : kVRs) {
      CHECK((ctx.*reg).u64[0] == 0x5A5A5A5A5A5A5A5Aull);
      CHECK((ctx.*reg).u64[1] == 0x5A5A5A5A5A5A5A5Aull);
    }
    CHECK(ctx.GetCR() == 0x89ABCDEF);
    CHECK(ctx.lr == 0x82001234);
    CHECK(ctx.fpscr.LoadFromHost() == rex::ppc::kRoundDown);
    CHECK(g_fiber_kthread == c.Load32(ctx.r13.u32 + 0x100));

    ctx.r3.u64 = fiber;
    rexshim_DeleteFiber(ctx, base);
    CHECK(memory->GetTitlePages() == used);
    rexshim_ConvertFiberToThread(ctx, base);
    ctx.fpscr.StoreToHost(rex::ppc::kRoundNearest);
  });
}

REX_TEST_CASE("fibers: ResolveGuestStackSize allows 12 KB fiber stacks", "[kernel][fibers]") {
  CHECK(rex::kernel::ResolveGuestStackSize(0x2000, 0x10000, 12 * 1024) == 0x3000);
  CHECK(rex::kernel::ResolveGuestStackSize(0, 0x10000, 12 * 1024) == 0x10000);
  CHECK(rex::kernel::ResolveGuestStackSize(0x3001, 0x10000, 12 * 1024) == 0x4000);
  CHECK(rex::kernel::ResolveGuestStackSize(0x2FFF, 0x10000, 12 * 1024) == 0x3000);
  CHECK(rex::kernel::ResolveGuestStackSize(0x3000, 0x10000, 12 * 1024) == 0x3000);
  CHECK(rex::kernel::ResolveGuestStackSize(0x4000, 0x10000, 12 * 1024) == 0x4000);
  CHECK(rex::kernel::ResolveGuestStackSize(1, 0x10000, 12 * 1024) == 0x3000);
  CHECK(rex::kernel::ResolveGuestStackSize(0, 0x1000, 12 * 1024) == 0x3000);
  CHECK(rex::kernel::ResolveGuestStackSize(0, 0, 12 * 1024) == 0x10000);
}

REX_TEST_CASE("Teardown frees a fiber context in a physical heap without breaking the lock order",
              "[kernel][fibers][lock_order]") {
#ifdef NDEBUG
  SKIP("lock order is checked in debug builds only");
#endif
  g_violations = 0;
  rex::platform::LockOrderHandler previous = nullptr;
  {
    KernelFixture fixture;
    fixture.RunOnGuestThread([](Caller& c) {
      const u32 context = StateOf(c.GetRuntime())
                              .GetAddressSpace()
                              ->SystemHeapAlloc(0x1000, 0x1000, rex::kernel::kSystemHeapPhysical);
      REQUIRE(context != 0);
      c.GetRuntime().GetThreadRegistry().RegisterFiber(
          context, rex::kernel::GuestFiber{nullptr, 0, context, 0, true});
    });
    previous = rex::platform::SetLockOrderHandler(&CountViolation);
  }
  rex::platform::SetLockOrderHandler(previous);
  CHECK(g_violations == 0);
}

namespace {

u32 g_multi_main = 0;
std::atomic<u32> g_multi_sum{0};

void MultiFiberBody(PPCContext& ctx, u8* base) {
  const u32 tag = ctx.r3.u32;
  for (int i = 0; i < 3; ++i) {
    g_multi_sum.fetch_add(tag, std::memory_order_relaxed);
    ctx.r3.u64 = g_multi_main;
    rexshim_SwitchToFiber(ctx, base);
  }
}

}  // namespace

REX_TEST_CASE("fibers: self-switch, unused fiber delete, and multi-fiber cache eviction",
              "[kernel][fiber][fibers]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    PPCContext& ctx = c.GetContext();
    auto* memory = StateOf(c.GetRuntime()).GetAddressSpace();
    u8* base = memory->GetVirtualMembase();
    auto& registry = c.GetRuntime().GetThreadRegistry();

    ctx.r3.u64 = 0;
    rexshim_ConvertThreadToFiber(ctx, base);
    g_multi_main = ctx.r3.u32;
    REQUIRE(g_multi_main != 0);

    // Self-switch preserves all non-volatile registers and guest stack pointer.
    const u64 saved_sp = ctx.r1.u64;
    Fill(ctx, 0xCAFE, 7.5, 0xA5);
    ctx.SetCR(0x13579BDF);
    ctx.lr = 0x82005678;
    ctx.r3.u64 = g_multi_main;
    rexshim_SwitchToFiber(ctx, base);
    CHECK(ctx.r1.u64 == saved_sp);
    CHECK(ctx.r14.u64 == 0xCAFE);
    CHECK(ctx.f14.f64 == 7.5);
    CHECK(ctx.GetCR() == 0x13579BDF);
    CHECK(ctx.lr == 0x82005678);

    const u32 body =
        StateOf(c.GetRuntime()).GetFunctionDispatcher()->AllocateThunk(&MultiFiberBody, 0);
    REQUIRE(body != 0);

    // Deleting a fiber that was never switched to frees all title pages and unregisters cleanly.
    const u32 pages_before = memory->GetTitlePages();
    ctx.r3.u64 = 0;
    ctx.r4.u64 = body;
    ctx.r5.u64 = 99;
    rexshim_CreateFiber(ctx, base);
    const u32 unused_fiber = ctx.r3.u32;
    REQUIRE(unused_fiber != 0);
    CHECK(registry.FindFiber(unused_fiber).has_value());
    ctx.r3.u64 = unused_fiber;
    rexshim_DeleteFiber(ctx, base);
    CHECK_FALSE(registry.FindFiber(unused_fiber).has_value());
    CHECK(memory->GetTitlePages() == pages_before);

    // Exercise 6 fibers (> 4-entry TLS cache) across multiple rounds, then delete and verify
    // cache invalidation.
    constexpr int kFiberCount = 6;
    std::vector<u32> fibers;
    fibers.reserve(kFiberCount);
    for (int i = 0; i < kFiberCount; ++i) {
      ctx.r3.u64 = 0;
      ctx.r4.u64 = body;
      ctx.r5.u64 = static_cast<u32>(i + 1);
      rexshim_CreateFiber(ctx, base);
      REQUIRE(ctx.r3.u32 != 0);
      fibers.push_back(ctx.r3.u32);
    }

    g_multi_sum.store(0, std::memory_order_relaxed);
    for (int round = 0; round < 3; ++round) {
      for (u32 f : fibers) {
        ctx.r3.u64 = f;
        rexshim_SwitchToFiber(ctx, base);
      }
    }
    // Sum of 1..6 = 21, 3 rounds = 63.
    CHECK(g_multi_sum.load(std::memory_order_relaxed) == 63);

    for (u32 f : fibers) {
      ctx.r3.u64 = f;
      rexshim_DeleteFiber(ctx, base);
      CHECK_FALSE(registry.FindFiber(f).has_value());
    }
    CHECK(memory->GetTitlePages() == pages_before);

    rexshim_ConvertFiberToThread(ctx, base);
    CHECK_FALSE(registry.FindFiber(g_multi_main).has_value());
  });
}

namespace {

rex::platform::Fiber* g_bench_main_host_fiber = nullptr;
int g_bench_host_rounds = 0;

void BenchHostFiber(void*) {
  while (g_bench_host_rounds > 0) {
    --g_bench_host_rounds;
    rex::platform::Fiber::SwitchTo(g_bench_main_host_fiber);
  }
  rex::platform::Fiber::SwitchTo(g_bench_main_host_fiber);
}

u32 g_bench_main_guest_fiber = 0;
int g_bench_guest_rounds = 0;

void BenchGuestFiber(PPCContext& ctx, u8* base) {
  while (g_bench_guest_rounds > 0) {
    --g_bench_guest_rounds;
    ctx.r3.u64 = g_bench_main_guest_fiber;
    rexshim_SwitchToFiber(ctx, base);
  }
  ctx.r3.u64 = g_bench_main_guest_fiber;
  rexshim_SwitchToFiber(ctx, base);
}

std::atomic<u32> g_bench_apc_count{0};

void BenchNoopAPC(PPCContext& ctx, u8*) {
  g_bench_apc_count.fetch_add(1, std::memory_order_relaxed);
  ctx.r3.u64 = 0;
}

}  // namespace

REX_TEST_CASE("Fiber and thread scheduler fast-path throughput microbenchmark",
              "[kernel][fiber][fibers][kernel_bench]") {
  using Clock = std::chrono::steady_clock;
  const auto ns_per_op = [](Clock::time_point t0, Clock::time_point t1, int ops) -> double {
    return std::chrono::duration<double, std::nano>(t1 - t0).count() / static_cast<double>(ops);
  };

  // 1. Host rex::platform::Fiber::SwitchTo round-trip throughput.
  constexpr int kHostRounds = 50'000;  // 100,000 switches
  g_bench_host_rounds = kHostRounds;
  g_bench_main_host_fiber = rex::platform::Fiber::ConvertCurrentThread();
  REQUIRE(g_bench_main_host_fiber != nullptr);
  auto* host_worker = rex::platform::Fiber::Create(size_t{256} * 1024, BenchHostFiber, nullptr);
  REQUIRE(host_worker != nullptr);

  const auto h0 = Clock::now();
  for (int i = 0; i < kHostRounds; ++i) {
    rex::platform::Fiber::SwitchTo(host_worker);
  }
  const auto h1 = Clock::now();
  CHECK(g_bench_host_rounds == 0);
  host_worker->Destroy();
  g_bench_main_host_fiber->Destroy();
  g_bench_main_host_fiber = nullptr;
  const double host_switch_ns = ns_per_op(h0, h1, kHostRounds * 2);

  // 2-6. Guest fiber switch, APC enqueue/deliver, HasPendingAPCs, TLS/lookup, and DPC drain.
  double guest_switch_ns = 0.0;
  double apc_roundtrip_ns = 0.0;
  double apc_empty_check_ns = 0.0;
  double tls_rw_ns = 0.0;
  double self_find_ns = 0.0;
  double dpc_drain_1t_ns = 0.0;
  double dpc_drain_4t_ns = 0.0;

  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto* process = StateOf(c.GetRuntime())
                        .GetAddressSpace()
                        ->TranslateVirtual<rex::kernel::X_KPROCESS*>(
                            StateOf(c.GetRuntime()).GetTitleProcess());
    process->tls_slot_size = static_cast<rex::u16>(4 * 32);
    process->tls_slot_bitmap[0] = ~0u;
  });

  fixture.RunOnGuestThread([&](Caller& c) {
    PPCContext& ctx = c.GetContext();
    auto* memory = StateOf(c.GetRuntime()).GetAddressSpace();
    u8* base = memory->GetVirtualMembase();
    auto* self = rex::kernel::KernelThread::GetCallingThread();
    auto& registry = c.GetRuntime().GetThreadRegistry();
    auto& dpc_queue = StateOf(c.GetRuntime()).GetDPCQueue();

    // 2. Guest SwitchToFiber round-trip throughput.
    constexpr int kGuestRounds = 25'000;  // 50,000 switches
    ctx.r3.u64 = 0;
    rexshim_ConvertThreadToFiber(ctx, base);
    g_bench_main_guest_fiber = ctx.r3.u32;
    REQUIRE(g_bench_main_guest_fiber != 0);
    const u32 body =
        StateOf(c.GetRuntime()).GetFunctionDispatcher()->AllocateThunk(&BenchGuestFiber, 0);
    REQUIRE(body != 0);
    ctx.r3.u64 = 0;
    ctx.r4.u64 = body;
    ctx.r5.u64 = 0;
    rexshim_CreateFiber(ctx, base);
    const u32 guest_worker = ctx.r3.u32;
    REQUIRE(guest_worker != 0);

    g_bench_guest_rounds = kGuestRounds;
    const auto g0 = Clock::now();
    for (int i = 0; i < kGuestRounds; ++i) {
      ctx.r3.u64 = guest_worker;
      rexshim_SwitchToFiber(ctx, base);
    }
    const auto g1 = Clock::now();
    CHECK(g_bench_guest_rounds == 0);
    ctx.r3.u64 = guest_worker;
    rexshim_DeleteFiber(ctx, base);
    rexshim_ConvertFiberToThread(ctx, base);
    guest_switch_ns = ns_per_op(g0, g1, kGuestRounds * 2);

    // 3. APC EnqueueAPC + DeliverAPCs throughput.
    constexpr int kApcIters = 20'000;
    const u32 apc_thunk =
        StateOf(c.GetRuntime()).GetFunctionDispatcher()->AllocateThunk(&BenchNoopAPC, 0);
    REQUIRE(apc_thunk != 0);
    g_bench_apc_count.store(0, std::memory_order_relaxed);
    const auto a0 = Clock::now();
    for (int i = 0; i < kApcIters; ++i) {
      self->EnqueueAPC(apc_thunk, 1, 2, 3);
      self->DeliverAPCs();
    }
    const auto a1 = Clock::now();
    CHECK(g_bench_apc_count.load(std::memory_order_relaxed) == kApcIters);
    apc_roundtrip_ns = ns_per_op(a0, a1, kApcIters);

    // 4. HasPendingAPCs empty-queue check throughput.
    constexpr int kPendingIters = 200'000;
    u32 pending_hits = 0;
    const auto p0 = Clock::now();
    for (int i = 0; i < kPendingIters; ++i) {
      pending_hits += self->HasPendingAPCs() ? 1u : 0u;
    }
    const auto p1 = Clock::now();
    CHECK(pending_hits == 0);
    apc_empty_check_ns = ns_per_op(p0, p1, kPendingIters);

    // 5. TLS SetTLSValue/GetTLSValue + ThreadRegistry::Find(self) throughput.
    constexpr int kTlsIters = 200'000;
    u64 tls_sum = 0;
    const auto t0 = Clock::now();
    for (int i = 0; i < kTlsIters; ++i) {
      const u32 slot = static_cast<u32>(i & 31);
      self->SetTLSValue(slot, static_cast<u32>(i));
      u32 v = 0;
      self->GetTLSValue(slot, &v);
      tls_sum += v;
    }
    const auto t1 = Clock::now();
    CHECK(tls_sum > 0);
    tls_rw_ns = ns_per_op(t0, t1, kTlsIters);

    constexpr int kFindIters = 200'000;
    const u32 my_id = self->GetThreadID();
    u64 find_sum = 0;
    const auto f0 = Clock::now();
    for (int i = 0; i < kFindIters; ++i) {
      auto pin = registry.Find(my_id);
      find_sum += pin ? pin->GetThreadID() : 0u;
    }
    const auto f1 = Clock::now();
    CHECK(find_sum == static_cast<u64>(kFindIters) * my_id);
    self_find_ns = ns_per_op(f0, f1, kFindIters);

    // 6. Dispatcher::Drain empty-queue throughput (1 thread and 4 concurrent threads).
    constexpr int kDrainIters = 200'000;
    const auto d0 = Clock::now();
    for (int i = 0; i < kDrainIters; ++i) {
      dpc_queue.Drain();
    }
    const auto d1 = Clock::now();
    dpc_drain_1t_ns = ns_per_op(d0, d1, kDrainIters);

    constexpr int kDrain4tIters = 100'000;
    std::vector<u32> workers;
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    for (int t = 0; t < 4; ++t) {
      workers.push_back(c.Spawn([&](Caller& w) {
        auto& q = StateOf(w.GetRuntime()).GetDPCQueue();
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
          std::this_thread::yield();
        }
        for (int i = 0; i < kDrain4tIters; ++i) {
          q.Drain();
        }
      }));
    }
    while (ready.load(std::memory_order_acquire) < 4) {
      std::this_thread::yield();
    }
    const auto d4_0 = Clock::now();
    go.store(true, std::memory_order_release);
    for (u32 h : workers) {
      rex::test::Join(c, h);
    }
    const auto d4_1 = Clock::now();
    dpc_drain_4t_ns = ns_per_op(d4_0, d4_1, kDrain4tIters * 4);
  });

  std::printf(
      "[bench] host_fiber_switch=%.1f ns/sw | guest_fiber_switch=%.1f ns/sw | "
      "apc_enq_deliv=%.1f ns/op | has_pending_apc=%.1f ns/op | tls_rw=%.1f ns/op | "
      "self_find=%.1f ns/op | dpc_drain_1t=%.1f ns/op | dpc_drain_4t=%.1f ns/op\n",
      host_switch_ns, guest_switch_ns, apc_roundtrip_ns, apc_empty_check_ns, tls_rw_ns,
      self_find_ns, dpc_drain_1t_ns, dpc_drain_4t_ns);
  std::fflush(stdout);
}
