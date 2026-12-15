/**
 * @file        ppc/vm/native_hooks.cpp
 *
 * @copyright   Copyright (c) 2026 ryancircelli
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "native_hooks.h"

#include <rex/memory/mapped_ptr.h>
#include <rex/ppc/mmio.h>

#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <map>
#include <mutex>
#include <utility>

namespace rex::ppc::vm {
namespace {

// ---------------------------------------------------------------------------------------------
// Guest memory, with the rules vm.cpp's Load and Store use.

constexpr uint32_t kMmioLo = MMIOBlockBase(MMIOBlock::kGPU);

bool IsMmio(uint32_t ea) {
  return ea - kMmioLo < 0x230000u && IsMMIOBlockAddress(ea);
}
uint8_t* Host(uint8_t* base, uint32_t ea) {
  return base + ea + memory::detail::PhysicalHostOffset(ea);
}
uint8_t Load8(uint8_t* base, uint32_t ea) {
  if (ea < kMmioLo) [[likely]]
    return base[ea];
  return IsMmio(ea) ? MMIOLoad8(ea) : *Host(base, ea);
}
uint16_t Load16(uint8_t* base, uint32_t ea) {
  if (IsMmio(ea)) [[unlikely]]
    return MMIOLoad16(ea);
  uint16_t v;
  std::memcpy(&v, ea < kMmioLo ? base + ea : Host(base, ea), 2);
  return std::byteswap(v);
}
void Store8(uint8_t* base, uint32_t ea, uint8_t v) {
  if (ea < kMmioLo) [[likely]] {
    base[ea] = v;
    return;
  }
  if (IsMmio(ea)) [[unlikely]]
    MMIONarrowStore(ea, 1);
  *Host(base, ea) = v;
}
void Store64(uint8_t* base, uint32_t ea, uint64_t v) {
  if (IsMmio(ea)) [[unlikely]] {
    MMIOStore32(ea, static_cast<uint32_t>(v >> 32));
    MMIOStore32(ea + 4, static_cast<uint32_t>(v));
    return;
  }
  v = std::byteswap(v);
  std::memcpy(ea < kMmioLo ? base + ea : Host(base, ea), &v, 8);
}

/** [ea, ea + n) is one host block: no wrap, no MMIO, not across the 0xE0000000 view offset. */
bool Flat(uint32_t ea, uint32_t n) {
  const uint64_t end = uint64_t{ea} + n;
  if (end <= kMmioLo || n == 0)
    return true;
  if (end > (uint64_t{1} << 32))
    return false;
  return ea >= 0xE0000000u || (ea >= kMmioLo + 0x230000u && end <= 0xE0000000u);
}
bool Overlap(uint32_t a, uint32_t an, uint32_t b, uint32_t bn) {
  return an && bn && uint64_t{a} < uint64_t{b} + bn && uint64_t{b} < uint64_t{a} + an;
}
/** Length argument r5 as the 32 bit count the routines use, if its high word is clear. */
bool Count(const PPCContext& c, uint32_t& n) {
  n = c.r5.u32;
  return (c.r5.u64 >> 32) == 0;
}

// ---------------------------------------------------------------------------------------------
// Routines. Each comment names the guest routine's observable behaviour the body reproduces.

// memcpy, both XDK layouts: std r3,-8(r1) first, forward copy in 8, 4 and 1 byte chunks, then
// ld r3,-8(r1) before each blr. Disjoint ranges come out as a plain copy.
bool RunMemcpy(PPCContext& c, uint8_t* base) {
  uint32_t n;
  const uint32_t dst = c.r3.u32, src = c.r4.u32, save = c.r1.u32 - 8;
  if (!Count(c, n) || !Flat(dst, n) || !Flat(src, n) || Overlap(dst, n, src, n) ||
      Overlap(dst, n, save, 8))  // the copy would change the r3 it reloads
    return false;
  Store64(base, save, c.r3.u64);
  if (n)
    std::memcpy(Host(base, dst), Host(base, src), n);
  return true;
}
// The older layout in a build whose three exits from the prefetching 128 byte loop read b .+0.
// They are reached only when source + count wraps past zero (a source below about 1 KiB), so a
// source below 64 KiB runs the title's own routine, those branches included.
bool RunMemcpyLowSourceGuest(PPCContext& c, uint8_t* base) {
  return c.r4.u32 >= 0x10000 && RunMemcpy(c, base);
}
void EnterMemcpy(PPCContext& c, uint8_t* base) {  // std r3,-8(r1)
  Store64(base, c.r1.u32 - 8, c.r3.u64);
}

// The small memcpy: r6 walks dst, r3 is returned untouched.
bool RunMemcpySmall(PPCContext& c, uint8_t* base) {
  uint32_t n;
  const uint32_t dst = c.r3.u32, src = c.r4.u32;
  if (!Count(c, n) || !Flat(dst, n) || !Flat(src, n) || Overlap(dst, n, src, n))
    return false;
  if (n)
    std::memcpy(Host(base, dst), Host(base, src), n);
  return true;
}
void EnterAddiR0R5(PPCContext& c, uint8_t*) {  // addi r0,r5,1
  c.r0.u64 = c.r5.u64 + 1;
}

// memset: fills with the low byte of r4; r6 walks dst, r3 is returned untouched.
bool RunMemset(PPCContext& c, uint8_t* base) {
  uint32_t n;
  const uint32_t dst = c.r3.u32;
  if (!Count(c, n) || !Flat(dst, n))
    return false;
  if (n)
    std::memset(Host(base, dst), c.r4.u8, n);
  return true;
}

// wcslen: r11 = r3; lhz until zero; r3 = srawi(r11 - r3, 1) - 1 on the 64 bit registers.
bool RunWcslen(PPCContext& c, uint8_t* base) {
  uint64_t p = c.r3.u64;
  while (Load16(base, static_cast<uint32_t>(p)) != 0)
    p += 2;
  p += 2;
  const int64_t half = static_cast<int32_t>(static_cast<uint32_t>(p - c.r3.u64)) >> 1;
  c.r3.s64 = half - 1;
  return true;
}

// strncpy: copies up to the NUL, then pads with zeros to r5 bytes. r3 is returned untouched. Every
// test of the count looks at its low word (cmplwi, and record forms set cr0 from 32 bits).
bool RunStrncpy(PPCContext& c, uint8_t* base) {
  uint64_t d = c.r3.u64, s = c.r4.u64, n = c.r5.u64;
  if (static_cast<uint32_t>(n) == 0)
    return true;
  for (;;) {
    const uint8_t ch = Load8(base, static_cast<uint32_t>(s++));
    Store8(base, static_cast<uint32_t>(d++), ch);
    if (ch == 0)
      break;
    if (static_cast<uint32_t>(--n) == 0)
      return true;
  }
  if (static_cast<uint32_t>(n) == 0 || static_cast<uint32_t>(n - 1) == 0)
    return true;
  const uint32_t pad = static_cast<uint32_t>(n - 1);  // bdnz tests the low word of CTR
  const uint32_t at = static_cast<uint32_t>(d);
  if (Flat(at, pad)) {
    if (pad)
      std::memset(Host(base, at), 0, pad);
    return true;
  }
  for (uint32_t i = 0; i < pad; ++i)
    Store8(base, at + i, 0);
  return true;
}

// strncmp: r3 = c1 - c2 of the last bytes compared; 0 when the low word of r5 is not positive
// (mr. sets cr0 from 32 bits).
bool RunStrncmp(PPCContext& c, uint8_t* base) {
  if (c.r5.s32 <= 0) {
    c.r3.u64 = 0;
    return true;
  }
  uint64_t a = c.r3.u64, b = c.r4.u64, ctr = c.r5.u64;
  for (;;) {
    const uint64_t c1 = Load8(base, static_cast<uint32_t>(a));
    const uint64_t c2 = Load8(base, static_cast<uint32_t>(b));
    c.r3.u64 = c1 - c2;
    if (static_cast<uint32_t>(--ctr) == 0 || c1 == 0 || c.r3.u64 != 0)
      return true;
    ++a;
    ++b;
  }
}

// _stricmp: ASCII A-Z folded to lower case; stops at the second string's NUL with the raw
// difference, else at the first folded difference. r3 = c1 - c2.
bool RunStricmp(PPCContext& c, uint8_t* base) {
  const auto fold = [](uint64_t ch) { return ch >= 'A' && ch <= 'Z' ? ch | 0x20 : ch; };
  uint64_t a = c.r3.u64, b = c.r4.u64;
  for (;;) {
    const uint64_t c2 = Load8(base, static_cast<uint32_t>(b++));
    const uint64_t c1 = Load8(base, static_cast<uint32_t>(a++));
    c.r3.u64 = c1 - c2;
    if (c2 == 0)
      return true;
    if (c1 == c2)
      continue;
    c.r3.u64 = fold(c1) - fold(c2);
    if (c.r3.u64 != 0)
      return true;
  }
}

// strchr: compares each byte with the low word of r4 (32 bit signed); r3 = match or 0. A zero r4
// finds the terminating NUL.
bool RunStrchr(PPCContext& c, uint8_t* base) {
  const int32_t want = static_cast<int32_t>(c.r4.u32);
  uint64_t p = c.r3.u64;
  for (;;) {
    const int32_t ch = Load8(base, static_cast<uint32_t>(p));
    if (want != 0 && ch == 0) {
      c.r3.u64 = 0;
      return true;
    }
    if (ch == want) {
      c.r3.u64 = p;
      return true;
    }
    ++p;
  }
}

// First instructions of the string routines. They never fall back today; these keep the fallback
// exact if a body ever declines.
void EnterMrR11R3(PPCContext& c, uint8_t*) {  // mr r11,r3
  c.r11.u64 = c.r3.u64;
}
void EnterStrncmp(PPCContext& c, uint8_t*) {  // mr. r0,r5 (cr0 from the low word, as the VM does)
  c.r0.u64 = c.r5.u64;
  c.cr0.Compare<int32_t>(c.r5.s32, 0, c.xer);
}
void EnterStricmp(PPCContext& c, uint8_t*) {  // addi r9,r3,-1
  c.r9.u64 = c.r3.u64 - 1;
}
void EnterStrchr(PPCContext& c, uint8_t* base) {  // lbz r6,0(r3)
  c.r6.u64 = Load8(base, c.r3.u32);
}

constexpr NativeHook kDefaultHooks[] = {
    {"memcpy", 290, 0xF861FFF8, 0xEE0EAEB1E0584297, &RunMemcpy, &EnterMemcpy},
    {"memcpy", 264, 0xF861FFF8, 0x96FB4040C0FBDA6F, &RunMemcpy, &EnterMemcpy},  // older XDK
    {"memcpy", 264, 0xF861FFF8, 0xA7EAD6E565BDE9F2, &RunMemcpyLowSourceGuest, &EnterMemcpy},
    {"memcpy_small", 42, 0x38050001, 0x81CB7E1479311598, &RunMemcpySmall, &EnterAddiR0R5},
    {"memset", 40, 0x38050001, 0x54D201DC8A21DABA, &RunMemset, &EnterAddiR0R5},
    {"wcslen", 9, 0x7C6B1B78, 0xC8CF84F32328841D, &RunWcslen, &EnterMrR11R3},
    {"strncpy", 23, 0x7C6B1B78, 0x4FD3A0B92256532B, &RunStrncpy, &EnterMrR11R3},
    {"strncmp", 19, 0x7CA02B79, 0xCA8CABA8989ACCC9, &RunStrncmp, &EnterStrncmp},
    {"_stricmp", 21, 0x3923FFFF, 0x355CDB990C9E2E72, &RunStricmp, &EnterStricmp},
    {"strchr", 15, 0x88C30000, 0x140529BD0E3BB6A4, &RunStrchr, &EnterStrchr},
};

// ---------------------------------------------------------------------------------------------
// Sites: one precompiled trampoline per bound routine, so the fallback knows its Vm and address.

// shortcut: sites are never released; fine while a process keeps one bridge Vm, free them per Vm
// if a tool ever creates many.
constexpr size_t kMaxSites = 256;

struct alignas(64) Site {
  Vm* vm = nullptr;
  uint32_t pc = 0;
  NativeHook hook{};
  std::atomic<uint64_t> calls{0};
  std::atomic<uint64_t> fallbacks{0};
};
Site g_sites[kMaxSites];
std::atomic<size_t> g_site_count{0};
std::mutex g_install_mutex;

template <size_t I>
void Trampoline(PPCContext& ctx, uint8_t* base) {
  Site& s = g_sites[I];
  s.calls.fetch_add(1, std::memory_order_relaxed);
  if (s.hook.run(ctx, base)) [[likely]]
    return;
  s.fallbacks.fetch_add(1, std::memory_order_relaxed);
  s.hook.enter(ctx, base);
  s.vm->Call(ctx, base, s.pc + 4);  // the body returns through LR, which Call restores
}
template <size_t... I>
constexpr std::array<HostFn, sizeof...(I)> MakeTrampolines(std::index_sequence<I...>) {
  return {&Trampoline<I>...};
}
constexpr auto kTrampolines = MakeTrampolines(std::make_index_sequence<kMaxSites>());

uint32_t Word(const uint8_t* base, uint32_t pc) {
  uint32_t w;
  std::memcpy(&w, base + pc + memory::detail::PhysicalHostOffset(pc), 4);
  return std::byteswap(w);
}
bool EndsCode(uint32_t w) {
  return w == 0 || w == 0x4E800020u || w == 0x4E800420u || (w >> 26 == 18 && !(w & 1));
}

}  // namespace

std::span<const NativeHook> DefaultNativeHooks() {
  return kDefaultHooks;
}

uint64_t NativeHookFingerprint(const uint8_t* base, uint32_t pc, uint32_t words) {
  uint64_t h = 0xCBF29CE484222325ull;
  const uint8_t* p = base + pc + memory::detail::PhysicalHostOffset(pc);
  for (uint32_t i = 0; i < 4 * words; ++i)
    h = (h ^ p[i]) * 0x100000001B3ull;
  return h;
}

size_t InstallNativeHooks(Vm& vm, uint8_t* base, uint32_t begin, uint32_t end,
                          std::span<const NativeHook> hooks) {
  std::lock_guard lock(g_install_mutex);
  size_t bound = 0;
  uint32_t prev = 0;
  for (uint64_t pc = begin; pc + 4 <= end; pc += 4) {
    const uint32_t w = Word(base, static_cast<uint32_t>(pc));
    const bool after_code_end = pc == begin || EndsCode(prev);
    prev = w;
    if (!after_code_end)
      continue;
    for (const NativeHook& h : hooks) {
      if (w != h.first || pc + 4ull * h.words > end ||
          NativeHookFingerprint(base, static_cast<uint32_t>(pc), h.words) != h.fnv)
        continue;
      const size_t i = g_site_count.load(std::memory_order_relaxed);
      if (i == kMaxSites || vm.IsHostFunction(static_cast<uint32_t>(pc)))
        break;
      Site& s = g_sites[i];
      s.vm = &vm;
      s.pc = static_cast<uint32_t>(pc);
      s.hook = h;
      g_site_count.store(i + 1, std::memory_order_release);
      vm.RegisterHostFunction(s.pc, kTrampolines[i]);
      ++bound;
      break;
    }
  }
  return bound;
}

std::vector<NativeHookStat> NativeHookStats() {
  std::map<std::string, NativeHookStat> by_name;
  const size_t n = g_site_count.load(std::memory_order_acquire);
  for (size_t i = 0; i < n; ++i) {
    NativeHookStat& st = by_name[g_sites[i].hook.name];
    st.name = g_sites[i].hook.name;
    ++st.sites;
    st.calls += g_sites[i].calls.load(std::memory_order_relaxed);
    st.fallbacks += g_sites[i].fallbacks.load(std::memory_order_relaxed);
  }
  std::vector<NativeHookStat> out;
  for (auto& [name, st] : by_name)
    out.push_back(st);
  return out;
}

void WriteNativeHookReport(std::FILE* out) {
  for (const NativeHookStat& st : NativeHookStats())
    std::fprintf(out, "native hook %-14s sites %llu, calls %llu, guest fallbacks %llu\n",
                 st.name.c_str(), static_cast<unsigned long long>(st.sites),
                 static_cast<unsigned long long>(st.calls),
                 static_cast<unsigned long long>(st.fallbacks));
}

}  // namespace rex::ppc::vm
