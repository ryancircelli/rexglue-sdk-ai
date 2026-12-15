/**
 * @file        tools/ppc_diff_fuzz/diff_fuzz_runtime.cpp
 *
 * @copyright   Copyright (c) 2026 ryancircelli
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// SPDX-License-Identifier: BSD-3-Clause

#include "diff_fuzz_runtime.h"

#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <unistd.h>

#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>
#include <new>
#include <stdexcept>

#include <rex/ppc/vm/vm.h>

namespace ppcfuzz {

namespace {

constexpr size_t kAddressSpace = size_t{1} << 32;

struct Rng {
  uint64_t s;
  uint64_t Next() {
    uint64_t z = (s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }
  uint32_t Below(uint32_t n) { return static_cast<uint32_t>(Next() % n); }
  bool Chance(uint32_t percent) { return Below(100) < percent; }
};

uint64_t EdgeGpr(Rng& rng) {
  static constexpr uint64_t kEdges[] = {
      0,
      1,
      2,
      0xFFFFFFFFFFFFFFFFull,
      0x000000007FFFFFFFull,
      0x0000000080000000ull,
      0xFFFFFFFF80000000ull,
      0x00000000FFFFFFFFull,
      0x0000000100000000ull,
      0x7FFFFFFFFFFFFFFFull,
      0x8000000000000000ull,
      0x00000000000000FFull,
      0x0000000000000080ull,
      0x0000000000008000ull,
      0x000000000000FFFFull,
      0xFFFFFFFFFFFF8000ull,
      0x000000000000001Full,
      0x0000000000000020ull,
      0x000000000000003Full,
      0x0000000000000040ull,
      0xDEADBEEF00000001ull,
      0x123456789ABCDEF0ull,
  };
  switch (rng.Below(4)) {
    case 0:
      return kEdges[rng.Below(std::size(kEdges))];
    case 1:
      return static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(rng.Next())));
    case 2:
      return rng.Next() & 0xFFFFFFFFull;  // clean upper half
    default:
      return rng.Next();
  }
}

double EdgeDouble(Rng& rng) {
  static const double kEdges[] = {
      0.0,
      -0.0,
      1.0,
      -1.0,
      0.5,
      -0.5,
      1.5,
      2.5,
      -2.5,
      3.0,
      1e300,
      -1e300,
      1e-300,
      std::numeric_limits<double>::infinity(),
      -std::numeric_limits<double>::infinity(),
      std::numeric_limits<double>::quiet_NaN(),
      std::numeric_limits<double>::denorm_min(),
      -std::numeric_limits<double>::denorm_min(),
      std::numeric_limits<double>::min(),
      std::numeric_limits<double>::max(),
      2147483647.0,
      2147483648.0,
      -2147483648.0,
      -2147483649.0,
      2147483647.5,
      -2147483648.5,
      4294967296.0,
      9223372036854775807.0,
      -9223372036854775808.0,
      1.8446744073709552e19,
      3.4028234663852886e38,
      3.4028235677973366e38,   // rounds to float infinity
      1.1754942106924411e-38,  // float subnormal
      1.401298464324817e-45,   // smallest float subnormal
      7.006492321624085e-46,   // below half of it
      0.1,
      -123456.789,
      1.0000001192092896,
  };
  switch (rng.Below(4)) {
    case 0:
    case 1:
      return kEdges[rng.Below(std::size(kEdges))];
    case 2: {
      // A float widened to double, often what single precision code holds.
      const float f = std::bit_cast<float>(static_cast<uint32_t>(rng.Next()));
      return static_cast<double>(f);
    }
    default:
      if (rng.Chance(20))
        return std::bit_cast<double>(0x7FF0000000000001ull | (rng.Next() & 0x0007FFFFFFFFFFFFull));
      return std::bit_cast<double>(rng.Next());
  }
}

uint32_t EdgeFloatBits(Rng& rng) {
  static constexpr uint32_t kEdges[] = {
      0x00000000, 0x80000000, 0x3F800000, 0xBF800000, 0x3F000000, 0x3FC00000, 0x40200000,
      0x7F800000, 0xFF800000, 0x7FC00000, 0xFFC00000, 0x7F800001, 0x7FA00000, 0x00000001,
      0x80000001, 0x007FFFFF, 0x00800000, 0x7F7FFFFF, 0xFF7FFFFF, 0x4F000000, 0xCF000000,
      0x4F800000, 0x5F000000, 0x3EAAAAAB, 0x447A0000, 0xC2C80000, 0x34000000, 0x4B000000,
  };
  switch (rng.Below(3)) {
    case 0:
      return kEdges[rng.Below(std::size(kEdges))];
    case 1:
      return std::bit_cast<uint32_t>(static_cast<float>(static_cast<int32_t>(rng.Next()) % 2000) /
                                     static_cast<float>(1 + rng.Below(64)));
    default:
      return static_cast<uint32_t>(rng.Next());
  }
}

// The register arrays below index from r0, r4, f0 and v0.
static_assert(offsetof(PPCContext, r2) - offsetof(PPCContext, r0) == 2 * sizeof(PPCRegister));
static_assert(offsetof(PPCContext, r31) - offsetof(PPCContext, r4) == 27 * sizeof(PPCRegister));
static_assert(offsetof(PPCContext, f31) - offsetof(PPCContext, f0) == 31 * sizeof(PPCRegister));
static_assert(offsetof(PPCContext, v127) - offsetof(PPCContext, v0) == 127 * sizeof(PPCVRegister));
static_assert(offsetof(PPCContext, cr7) - offsetof(PPCContext, cr0) == 7 * sizeof(PPCCRRegister));

PPCRegister& Gpr(PPCContext& c, int i) {
  if (i == 3)
    return c.r3;
  if (i < 3)
    return (&c.r0)[i];
  return (&c.r4)[i - 4];
}
const PPCRegister& Gpr(const PPCContext& c, int i) {
  return Gpr(const_cast<PPCContext&>(c), i);
}

uint32_t CanonicalCsr() {
  static const uint32_t csr = [] {
    PPCFPSCRRegister f;
    f.InitHost();
    return f.csr & ~static_cast<uint32_t>(PPCFPSCRRegister::kFlushMask);
  }();
  return csr;
}

// Fault catching around one run: a fault or a hung loop returns to the run instead of killing the
// whole sweep.
thread_local sigjmp_buf* t_jump = nullptr;
thread_local std::string t_fault;

void OnFault(int) {
  if (t_jump)
    siglongjmp(*t_jump, 1);
  _exit(99);
}

struct FaultScope {
  struct sigaction old_segv{}, old_bus{}, old_ill{}, old_alrm{}, old_fpe{};
  FaultScope() {
    struct sigaction sa{};
    sa.sa_handler = OnFault;
    sa.sa_flags = SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &old_segv);
    sigaction(SIGBUS, &sa, &old_bus);
    sigaction(SIGILL, &sa, &old_ill);
    sigaction(SIGFPE, &sa, &old_fpe);
    sigaction(SIGALRM, &sa, &old_alrm);
    itimerval t{};
    t.it_value.tv_sec = 2;
    setitimer(ITIMER_REAL, &t, nullptr);
  }
  ~FaultScope() {
    itimerval t{};
    setitimer(ITIMER_REAL, &t, nullptr);
    sigaction(SIGSEGV, &old_segv, nullptr);
    sigaction(SIGBUS, &old_bus, nullptr);
    sigaction(SIGILL, &old_ill, nullptr);
    sigaction(SIGFPE, &old_fpe, nullptr);
    sigaction(SIGALRM, &old_alrm, nullptr);
  }
};

void Enter(const State& in, GuestMemory& memory, PPCContext& ctx) {
  std::memcpy(memory.base() + kScratchBase, in.scratch, kScratchSize);
  std::memcpy(static_cast<void*>(&ctx), &in.ctx, sizeof(PPCContext));
  ctx.fpscr.SetCSR(ctx.fpscr.csr);
}

void Leave(const PPCContext& ctx, GuestMemory& memory, State& out) {
  std::memcpy(static_cast<void*>(&out.ctx), &ctx, sizeof(PPCContext));
  std::memcpy(out.scratch, memory.base() + kScratchBase, kScratchSize);
  PPCFPSCRRegister host;
  host.SetCSR(CanonicalCsr());
}

std::string Hex64(uint64_t v) {
  return std::format("{:016X}", v);
}

std::string FprText(uint64_t bits) {
  return std::format("{:016X} ({})", bits, std::bit_cast<double>(bits));
}

std::string VrText(const PPCVRegister& v) {
  return std::format("[{:08X} {:08X} {:08X} {:08X}]", v.u32[3], v.u32[2], v.u32[1], v.u32[0]);
}

}  // namespace

const std::string& LastFault() {
  return t_fault;
}

GuestMemory::GuestMemory() {
  void* p = mmap(nullptr, kAddressSpace, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (p == MAP_FAILED)
    throw std::runtime_error("cannot reserve the 4 GiB guest address space");
  base_ = static_cast<uint8_t*>(p);
}

GuestMemory::~GuestMemory() {
  munmap(base_, kAddressSpace);
}

void GuestMemory::PutCode(uint32_t address, const uint32_t* words, size_t count) {
  for (size_t i = 0; i < count; ++i) {
    const uint32_t be = std::byteswap(words[i]);
    std::memcpy(base_ + address + 4 * i, &be, 4);
  }
}

void InitState(uint64_t seed, State& state) {
  Rng rng{seed * 0x2545F4914F6CDD1Dull + 0x1234567};
  std::memset(static_cast<void*>(&state.ctx), 0, sizeof(PPCContext));
  new (&state.ctx) PPCContext();
  PPCContext& c = state.ctx;
  for (int i = 0; i < 32; ++i)
    Gpr(c, i).u64 = EdgeGpr(rng);
  c.r1.u64 = kStackPointer;
  c.r13.u64 = 0x00007000;
  for (int i = 0; i < 32; ++i)
    (&c.f0)[i].f64 = EdgeDouble(rng);
  for (int i = 0; i < 128; ++i) {
    PPCVRegister& v = (&c.v0)[i];
    const uint32_t kind = rng.Below(4);
    for (int lane = 0; lane < 4; ++lane) {
      v.u32[lane] = kind == 0   ? static_cast<uint32_t>(rng.Next())
                    : kind == 1 ? static_cast<uint32_t>(EdgeGpr(rng))
                                : EdgeFloatBits(rng);
    }
  }
  for (int i = 0; i < 8; ++i)
    (&c.cr0)[i].SetRaw(rng.Below(16));
  c.xer.so = rng.Below(2);
  c.xer.ov = rng.Below(2);
  c.xer.ca = rng.Below(2);
  c.ctr.u64 = rng.Chance(50) ? rng.Below(8) : EdgeGpr(rng);
  c.reserved.u64 = 0;
  c.vscr.nj = rng.Below(2);
  c.vscr.sat = rng.Below(2);
  c.fpscr.csr = CanonicalCsr();
  c.lr = rex::ppc::vm::kVmExitAddress;  // what Vm::Call installs, so mflr reads the same

  for (uint32_t off = 0; off < kScratchSize; off += 8) {
    uint64_t v;
    switch (rng.Below(4)) {
      case 0:
        v = std::bit_cast<uint64_t>(EdgeDouble(rng));
        break;
      case 1:
        v = (static_cast<uint64_t>(EdgeFloatBits(rng)) << 32) | EdgeFloatBits(rng);
        break;
      case 2:
        v = EdgeGpr(rng);
        break;
      default:
        v = rng.Next();
        break;
    }
    v = std::byteswap(v);
    std::memcpy(state.scratch + off, &v, 8);
  }
}

bool RunAot(AotFn fn, const State& in, GuestMemory& memory, State& out) {
  alignas(0x40) static thread_local PPCContext ctx;
  sigjmp_buf jump;
  bool ok = true;
  {
    FaultScope scope;
    Enter(in, memory, ctx);
    t_jump = &jump;
    t_fault.clear();
    if (sigsetjmp(jump, 1) == 0) {
      try {
        fn(ctx, memory.base());
      } catch (const std::exception& e) {
        t_fault = e.what();
        ok = false;
      }
    } else {
      t_fault = "signal";
      ok = false;
    }
    t_jump = nullptr;
  }
  Leave(ctx, memory, out);
  return ok;
}

bool RunVm(rex::ppc::vm::Vm& vm, uint32_t pc, const State& in, GuestMemory& memory, State& out) {
  alignas(0x40) static thread_local PPCContext ctx;
  sigjmp_buf jump;
  bool ok = true;
  {
    FaultScope scope;
    Enter(in, memory, ctx);
    t_jump = &jump;
    t_fault.clear();
    if (sigsetjmp(jump, 1) == 0) {
      try {
        ok = vm.Call(ctx, memory.base(), pc);
      } catch (const std::exception& e) {
        t_fault = e.what();
        ok = false;
      }
    } else {
      t_fault = "signal";
      ok = false;
    }
    t_jump = nullptr;
  }
  Leave(ctx, memory, out);
  return ok;
}

std::vector<FieldDiff> Compare(const State& a, const State& b, Profile profile) {
  std::vector<FieldDiff> diffs;
  const PPCContext& x = a.ctx;
  const PPCContext& y = b.ctx;
  const bool game = profile == Profile::kGame;
  for (int i = 0; i < 32; ++i) {
    if (game && (i == 0 || i == 11 || i == 12))
      continue;
    if (Gpr(x, i).u64 != Gpr(y, i).u64)
      diffs.push_back({std::format("r{}", i), Hex64(Gpr(x, i).u64), Hex64(Gpr(y, i).u64)});
  }
  for (int i = game ? 1 : 0; i < 32; ++i) {
    const uint64_t p = (&x.f0)[i].u64, q = (&y.f0)[i].u64;
    if (p != q)
      diffs.push_back({std::format("f{}", i), FprText(p), FprText(q)});
  }
  for (int i = 0; i < 128; ++i) {
    if (game && i >= 32 && i < 64)
      continue;
    const PPCVRegister& p = (&x.v0)[i];
    const PPCVRegister& q = (&y.v0)[i];
    if (std::memcmp(&p, &q, sizeof(p)) != 0)
      diffs.push_back({std::format("v{}", i), VrText(p), VrText(q)});
  }
  if (!game) {
    for (int i = 0; i < 8; ++i) {
      const PPCCRRegister& p = (&x.cr0)[i];
      const PPCCRRegister& q = (&y.cr0)[i];
      if (p.lt != q.lt || p.gt != q.gt || p.eq != q.eq || p.so != q.so)
        diffs.push_back({std::format("cr{}", i),
                         std::format("lt={} gt={} eq={} so={}", p.lt, p.gt, p.eq, p.so),
                         std::format("lt={} gt={} eq={} so={}", q.lt, q.gt, q.eq, q.so)});
    }
    if (x.xer.ca != y.xer.ca)
      diffs.push_back({"xer.ca", std::to_string(x.xer.ca), std::to_string(y.xer.ca)});
    if (x.xer.ov != y.xer.ov)
      diffs.push_back({"xer.ov", std::to_string(x.xer.ov), std::to_string(y.xer.ov)});
    if (x.xer.so != y.xer.so)
      diffs.push_back({"xer.so", std::to_string(x.xer.so), std::to_string(y.xer.so)});
    if (x.ctr.u64 != y.ctr.u64)
      diffs.push_back({"ctr", Hex64(x.ctr.u64), Hex64(y.ctr.u64)});
  }
  if (x.vscr.sat != y.vscr.sat)
    diffs.push_back({"vscr.sat", std::to_string(x.vscr.sat), std::to_string(y.vscr.sat)});
  if (x.vscr.nj != y.vscr.nj)
    diffs.push_back({"vscr.nj", std::to_string(x.vscr.nj), std::to_string(y.vscr.nj)});
  const uint32_t round_x = x.fpscr.csr & PPCFPSCRRegister::kRoundMaskVal;
  const uint32_t round_y = y.fpscr.csr & PPCFPSCRRegister::kRoundMaskVal;
  if (round_x != round_y)
    diffs.push_back({"fpscr.rn", std::format("{:X}", round_x), std::format("{:X}", round_y)});
  size_t shown = 0;
  for (uint32_t off = 0; off < kScratchSize; off += 4) {
    if (std::memcmp(a.scratch + off, b.scratch + off, 4) == 0)
      continue;
    if (++shown > 8) {
      diffs.push_back({"mem[...]", "more", "more"});
      break;
    }
    uint32_t p, q;
    std::memcpy(&p, a.scratch + off, 4);
    std::memcpy(&q, b.scratch + off, 4);
    diffs.push_back({std::format("mem[0x{:08X}]", kScratchBase + off),
                     std::format("{:08X}", std::byteswap(p)),
                     std::format("{:08X}", std::byteswap(q))});
  }
  return diffs;
}

std::string FormatDiffs(const std::vector<FieldDiff>& diffs, const char* a_name,
                        const char* b_name) {
  std::string text;
  for (const auto& d : diffs)
    text += std::format("  {}: {}={} {}={}\n", d.field, a_name, d.a, b_name, d.b);
  return text;
}

}  // namespace ppcfuzz
