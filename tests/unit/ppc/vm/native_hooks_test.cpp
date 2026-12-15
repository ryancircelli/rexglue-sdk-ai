/**
 * @file        tests/unit/ppc/vm/native_hooks_test.cpp
 *
 * @copyright   Copyright (c) 2026 ryancircelli
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <new>
#include <string>
#include <vector>

#include "native_hooks.h"
#include "ppc_asm.h"
#include "vm_test_util.h"

using namespace vmtest;
using rex::ppc::vm::DefaultNativeHooks;
using rex::ppc::vm::InstallNativeHooks;
using rex::ppc::vm::kVmExitAddress;
using rex::ppc::vm::NativeHook;
using rex::ppc::vm::NativeHookFingerprint;
using rex::ppc::vm::NativeHookStats;
using rex::ppc::vm::Vm;

namespace {

constexpr uint32_t kCode = 0x00010000;
constexpr uint32_t kCaller = 0x00008000;  // guest code that reaches kCode through bl
constexpr uint32_t kData = 0x00100000;
constexpr uint32_t kDataSize = 0x40000;
constexpr uint32_t kStack = 0x00200000;  // r1; the red zone sits below it

void ResetContext(PPCContext& c, Rng& rng) {
  std::memset(static_cast<void*>(&c), 0, sizeof(c));
  new (&c) PPCContext();
  for (unsigned i = 0; i < 32; ++i)
    Gpr(c, i).u64 = uint64_t{rng.Next()} << 32 | rng.Next();
  for (unsigned i = 0; i < 32; ++i)
    Fpr(c, i).u64 = uint64_t{rng.Next()} << 32 | rng.Next();
  c.r1.u64 = kStack;
  c.lr = kVmExitAddress;
}

/** "" if everything the PowerPC ABI keeps across a call matches, else what differs. */
std::string AbiDiff(PPCContext& a, PPCContext& b) {
  for (unsigned i : {1u, 2u, 3u})
    if (Gpr(a, i).u64 != Gpr(b, i).u64)
      return "r" + std::to_string(i);
  for (unsigned i = 13; i < 32; ++i)
    if (Gpr(a, i).u64 != Gpr(b, i).u64)
      return "r" + std::to_string(i);
  for (unsigned i = 0; i < 32; ++i)
    if (Fpr(a, i).u64 != Fpr(b, i).u64)
      return "f" + std::to_string(i);
  for (unsigned i = 0; i < 128; ++i)
    if (std::memcmp(&Vr(a, i), &Vr(b, i), 16) != 0)
      return "v" + std::to_string(i);
  for (unsigned i = 2; i < 5; ++i)
    if ((&a.cr0)[i].GetRaw() != (&b.cr0)[i].GetRaw())
      return "cr" + std::to_string(i);
  return a.lr == b.lr ? "" : "lr";
}

/** mflr r20; bl kCode; mtlr r20; blr at kCaller: the hook is then entered the way titles call it.
 */
void PlaceCaller(GuestMemory& mem) {
  ppcasm::Asm a(kCaller);
  a.mflr(20);
  a.Emit(0x48000001u | ((kCode - a.pc()) & 0x03FFFFFCu));
  a.mtlr(20);
  a.blr();
  a.Place(mem.base);
}

/** A copy of h that always declines, so every call applies enter and runs the guest body. */
NativeHook Declining(NativeHook h) {
  h.run = [](PPCContext&, uint8_t*) { return false; };
  return h;
}

/** The default hook named name with its fingerprint moved to the body assembled in a. */
NativeHook HookFor(const char* name, const ppcasm::Asm& a, const GuestMemory& mem) {
  for (NativeHook h : DefaultNativeHooks())
    if (std::string(h.name) == name) {
      h.words = (a.pc() - kCode) / 4;
      h.first = mem.Get32(kCode);
      h.fnv = NativeHookFingerprint(mem.base, kCode, h.words);
      return h;
    }
  FAIL("no default hook " << name);
  return {};
}

uint64_t Fallbacks(const char* name) {
  for (const auto& st : NativeHookStats())
    if (st.name == name)
      return st.fallbacks;
  return 0;
}

// A forward byte copy that saves and reloads r3 the way the XDK memcpy does.
void SyntheticMemcpy(ppcasm::Asm& a) {
  a.std_(3, -8, 1);
  a.cmplwi(0, 5, 0);
  a.beq(0, "done");
  a.mtctr(5);
  a.mr(6, 3);
  a.Label("loop");
  a.lbz(7, 0, 4);
  a.stb(7, 0, 6);
  a.addi(4, 4, 1);
  a.addi(6, 6, 1);
  a.bdnz("loop");
  a.Label("done");
  a.ld(3, -8, 1);
  a.blr();
}

// A byte fill that starts like the XDK memset (addi r0,r5,1) and walks dst in r6.
void SyntheticMemset(ppcasm::Asm& a) {
  a.addi(0, 5, 1);
  a.mtctr(0);
  a.mr(6, 3);
  a.b("check");
  a.Label("loop");
  a.stb(4, 0, 6);
  a.addi(6, 6, 1);
  a.Label("check");
  a.bdnz("loop");
  a.blr();
}

}  // namespace

TEST_CASE("Native hooks bind only whole bodies after the end of other code", "[ppc_vm]") {
  GuestMemory mem;
  ppcasm::Asm a(kCode);
  SyntheticMemcpy(a);
  a.Place(mem.base);
  const NativeHook h = HookFor("memcpy", a, mem);
  const uint32_t end = a.pc();

  Vm vm;
  CHECK(InstallNativeHooks(vm, mem.base, kCode, end, {&h, 1}) == 1);
  CHECK(vm.IsHostFunction(kCode));

  SECTION("a changed word is not the routine") {
    mem.Put32(kCode + 8, mem.Get32(kCode + 8) ^ 0x10);
    Vm other;
    CHECK(InstallNativeHooks(other, mem.base, kCode, end, {&h, 1}) == 0);
  }
  SECTION("a body that runs past the range is not bound") {
    Vm other;
    CHECK(InstallNativeHooks(other, mem.base, kCode, end - 4, {&h, 1}) == 0);
  }
  SECTION("code that falls through into the body is not an entry") {
    ppcasm::Asm b(kCode + 0x1000);
    b.li(9, 1);
    SyntheticMemcpy(b);
    b.Place(mem.base);
    Vm other;
    CHECK(InstallNativeHooks(other, mem.base, kCode + 0x1000, b.pc(), {&h, 1}) == 0);
    mem.Put32(kCode + 0x1000, 0x4E800020);  // blr: now the body starts a routine
    CHECK(InstallNativeHooks(other, mem.base, kCode + 0x1000, b.pc(), {&h, 1}) == 1);
  }
}

TEST_CASE("Native memcpy and memset match the guest routines, fallbacks included", "[ppc_vm]") {
  for (const char* name : {"memcpy", "memset"}) {
    GuestMemory hooked_mem, plain_mem;
    ppcasm::Asm a(kCode);
    if (std::string(name) == "memcpy")
      SyntheticMemcpy(a);
    else
      SyntheticMemset(a);
    a.Place(hooked_mem.base);
    a.Place(plain_mem.base);
    PlaceCaller(hooked_mem);
    PlaceCaller(plain_mem);
    const NativeHook h = HookFor(name, a, hooked_mem);
    Vm hooked, plain;
    REQUIRE(InstallNativeHooks(hooked, hooked_mem.base, kCode, a.pc(), {&h, 1}) == 1);

    const uint64_t fallbacks_before = Fallbacks(name);
    Rng rng{0x1234567u};
    for (int i = 0; i < 3000; ++i) {
      INFO(name << " case " << i);
      for (uint32_t j = 0; j < kDataSize; j += 4)
        hooked_mem.Put32(kData + j, rng.Next());
      std::memcpy(plain_mem.base + kData, hooked_mem.base + kData, kDataSize);
      std::memset(hooked_mem.base + kStack - 64, 0xCD, 64);
      std::memset(plain_mem.base + kStack - 64, 0xCD, 64);
      PPCContext h_ctx, p_ctx;
      ResetContext(h_ctx, rng);
      const uint32_t mode = rng.Next() % 8;
      h_ctx.r3.u64 = kData + rng.Next() % 0x8000;
      // Mostly disjoint ranges; mode 0-2 overlap in either direction or exactly.
      h_ctx.r4.u64 = mode < 3 ? h_ctx.r3.u64 + static_cast<int32_t>(rng.Next() % 64) - 32
                              : kData + 0x10000 + rng.Next() % 0x8000;
      h_ctx.r5.u64 = rng.Next() % 600;
      if (mode == 3)
        h_ctx.r5.u64 |= uint64_t{1 + rng.Next() % 3} << 32;  // a count the native path refuses
      CopyContext(p_ctx, h_ctx);
      REQUIRE(hooked.Call(h_ctx, hooked_mem.base, i % 2 ? kCaller : kCode));
      REQUIRE(plain.Call(p_ctx, plain_mem.base, i % 2 ? kCaller : kCode));
      const std::string diff = AbiDiff(h_ctx, p_ctx);
      INFO(diff);
      REQUIRE(diff.empty());
      REQUIRE(std::memcmp(hooked_mem.base + kData, plain_mem.base + kData, kDataSize) == 0);
      REQUIRE(std::memcmp(hooked_mem.base + kStack - 64, plain_mem.base + kStack - 64, 64) == 0);
    }
    CHECK(Fallbacks(name) > fallbacks_before);
  }
}

TEST_CASE("The memcpy layout with dead loop exits leaves low sources to the guest", "[ppc_vm]") {
  GuestMemory mem;
  ppcasm::Asm a(kCode);
  SyntheticMemcpy(a);
  a.Place(mem.base);
  PlaceCaller(mem);
  NativeHook h{};
  for (const NativeHook& d : DefaultNativeHooks())
    if (d.fnv == 0xA7EAD6E565BDE9F2ull)
      h = d;
  REQUIRE(h.run);
  h.first = mem.Get32(kCode);
  h.fnv = NativeHookFingerprint(mem.base, kCode, h.words = (a.pc() - kCode) / 4);
  Vm vm;
  REQUIRE(InstallNativeHooks(vm, mem.base, kCode, a.pc(), {&h, 1}) == 1);
  for (const uint32_t src : {0x2000u, 0xFFF0u, 0x10000u, kData + 0x10000}) {
    INFO("source " << std::hex << src);
    for (uint32_t j = 0; j < 256; ++j)
      mem.base[src + j] = static_cast<uint8_t>(j * 7 + src);
    PPCContext c;
    Rng rng{3};
    ResetContext(c, rng);
    c.r3.u64 = kData;
    c.r4.u64 = src;
    c.r5.u64 = 256;
    const uint64_t before = Fallbacks("memcpy");
    REQUIRE(vm.Call(c, mem.base, kCaller));
    CHECK(c.r3.u64 == kData);
    CHECK(std::memcmp(mem.base + kData, mem.base + src, 256) == 0);
    CHECK(Fallbacks("memcpy") - before == (src < 0x10000 ? 1u : 0u));
  }
}

TEST_CASE("Native string routines return what the XDK routines return", "[ppc_vm]") {
  GuestMemory mem;
  // The string routines never run their guest body, so any body can carry their fingerprint.
  ppcasm::Asm a(kCode);
  a.li(3, -1);
  a.blr();
  a.Place(mem.base);
  const auto run = [&](const char* name, uint64_t r3, uint64_t r4, uint64_t r5) {
    const NativeHook h = HookFor(name, a, mem);
    Vm vm;
    REQUIRE(InstallNativeHooks(vm, mem.base, kCode, a.pc(), {&h, 1}) == 1);
    PPCContext c;
    Rng rng{7};
    ResetContext(c, rng);
    c.r3.u64 = r3;
    c.r4.u64 = r4;
    c.r5.u64 = r5;
    REQUIRE(vm.Call(c, mem.base, kCode));
    return c.r3.s64;
  };
  const auto put = [&](uint32_t ea, const char* s) {
    std::memcpy(mem.base + ea, s, std::strlen(s) + 1);
  };
  constexpr uint32_t s1 = kData, s2 = kData + 0x100;

  put(s1, "abc");
  put(s2, "abd");
  CHECK(run("strncmp", s1, s2, 3) == 'c' - 'd');
  CHECK(run("strncmp", s1, s2, 2) == 0);
  CHECK(run("strncmp", s1, s2, 0) == 0);
  CHECK(run("strncmp", s1, s2, 0x80000000u) == 0);  // mr. tests the low word as signed
  CHECK(run("strncmp", s1, s2, uint64_t{1} << 63 | 3) == 'c' - 'd');
  put(s2, "");
  CHECK(run("strncmp", s1, s2, 5) == 'a');

  put(s1, "Hello[");
  put(s2, "hELLo{");
  CHECK(run("_stricmp", s1, s2, 0) == '[' - '{');  // only A-Z fold
  put(s2, "hELLo[");
  CHECK(run("_stricmp", s1, s2, 0) == 0);
  put(s2, "");
  CHECK(run("_stricmp", s1, s2, 0) == 'H');  // the second NUL returns the raw difference

  put(s1, "find me");
  CHECK(run("strchr", s1, 'm', 0) == s1 + 5);
  CHECK(run("strchr", s1, 'z', 0) == 0);
  CHECK(run("strchr", s1, 0, 0) == s1 + 7);
  CHECK(run("strchr", s1, 0x100 + 'm', 0) == 0);  // compared as a 32 bit int, not a char

  for (uint32_t i = 0; i < 5; ++i)
    mem.Put16(s2 + 2 * i, 'w');
  mem.Put16(s2 + 10, 0);
  CHECK(run("wcslen", s2, 0, 0) == 5);

  std::memset(mem.base + s2, 0x55, 16);
  put(s1, "ab");
  CHECK(run("strncpy", s2, s1, 6) == s2);
  CHECK(std::memcmp(mem.base + s2, "ab\0\0\0\0\x55", 7) == 0);
  CHECK(run("strncpy", s2, s1, uint64_t{1} << 32) == s2);  // cmplwi: a zero low word copies nothing
}

// Bit exactness against the real routines: REX_VM_NATIVE_HOOK_BODIES names a folder of .bin files,
// each the raw bytes of one routine taken from a title (never committed). Each file must match a
// default hook; every case then runs once natively and once as guest code, and again with every
// call declined, which checks each hook's enter.
TEST_CASE("Native hooks match the title's own routines", "[ppc_vm]") {
  const char* dir = std::getenv("REX_VM_NATIVE_HOOK_BODIES");
  if (!dir)
    SKIP("REX_VM_NATIVE_HOOK_BODIES is not set");
  size_t files = 0;
  for (const auto& entry : std::filesystem::directory_iterator(dir)) {
    if (entry.path().extension() != ".bin")
      continue;
    std::ifstream f(entry.path(), std::ios::binary);
    const std::vector<char> body{std::istreambuf_iterator<char>(f), {}};
    GuestMemory hooked_mem, plain_mem;
    std::memcpy(hooked_mem.base + kCode, body.data(), body.size());
    std::memcpy(plain_mem.base + kCode, body.data(), body.size());
    PlaceCaller(hooked_mem);
    PlaceCaller(plain_mem);
    const uint32_t end = kCode + static_cast<uint32_t>(body.size());
    const NativeHook* hook = nullptr;
    for (const NativeHook& h : DefaultNativeHooks())
      if (h.words * 4 == body.size() &&
          NativeHookFingerprint(plain_mem.base, kCode, h.words) == h.fnv)
        hook = &h;
    INFO(entry.path().filename().string());
    REQUIRE(hook);
    ++files;
    const std::string name = hook->name;
    const bool copy = name.starts_with("memcpy"), fill = name == "memset";
    const bool wide = name == "wcslen";
    // Natively, then with every call declined: enter plus the title's body must give the same.
    for (bool decline : {false, true}) {
      const NativeHook use = decline ? Declining(*hook) : *hook;
      Vm hooked, plain;
      REQUIRE(InstallNativeHooks(hooked, hooked_mem.base, kCode, end, {&use, 1}) == 1);
      Rng rng{0xC0FFEEu + static_cast<uint32_t>(files) + (decline ? 0x100u : 0u)};
      uint64_t guest_ns = 0, native_ns = 0;
      // Low memory as a copy source, so memcpy layouts that decline low sources are exercised.
      constexpr uint32_t kLow = 0x1000, kLowSize = 0x6000;
      for (int i = 0; i < 4000; ++i) {
        INFO(entry.path().filename().string()
             << " (" << name << ") case " << i << (decline ? " declined" : ""));
        // Data: mostly short strings of letters around the case boundaries, NULs, high bytes.
        static constexpr char kAlphabet[] = "aAbBzZ@[`{09 \x7F\x80\xFF";
        for (uint32_t j = 0; j < kDataSize; ++j) {
          const uint32_t r = rng.Next();
          hooked_mem.base[kData + j] = r % 23 == 0      ? 0
                                       : (copy || fill) ? static_cast<uint8_t>(r >> 8)
                                                        : kAlphabet[(r >> 8) % 17];
        }
        if (!copy && !fill && i % 3 == 0)  // equal prefixes for the compares
          std::memcpy(hooked_mem.base + kData + 0x10000, hooked_mem.base + kData, 0x8000);
        std::memcpy(plain_mem.base + kData, hooked_mem.base + kData, kDataSize);
        if (copy)
          for (uint32_t j = 0; j < kLowSize; j += 4) {
            hooked_mem.Put32(kLow + j, rng.Next());
            plain_mem.Put32(kLow + j, hooked_mem.Get32(kLow + j));
          }
        std::memset(hooked_mem.base + kStack - 64, 0xCD, 64);
        std::memset(plain_mem.base + kStack - 64, 0xCD, 64);

        PPCContext h_ctx, p_ctx;
        ResetContext(h_ctx, rng);
        const uint32_t mode = rng.Next() % 10;
        h_ctx.r3.u64 = kData + rng.Next() % 0x8000;
        h_ctx.r4.u64 = copy && mode < 3
                           ? h_ctx.r3.u64 + static_cast<int32_t>(rng.Next() % 300) - 150
                       : copy && mode == 3   ? kLow + rng.Next() % 0x3000  // a low source
                       : !copy && i % 3 == 0 ? h_ctx.r3.u64 + 0x10000      // the equal prefix copy
                                             : kData + 0x10000 + rng.Next() % 0x8000;
        if (wide)
          h_ctx.r3.u64 &= ~uint64_t{1};
        if (name == "strchr")
          h_ctx.r4.u64 = mode < 4   ? kAlphabet[rng.Next() % 17]
                         : mode < 6 ? 0
                                    : uint64_t{rng.Next()} << 32 | rng.Next();
        else if (fill)
          h_ctx.r4.u64 = uint64_t{rng.Next()} << 32 | rng.Next();
        h_ctx.r5.u64 = copy && mode == 3 ? rng.Next() % 0x3000
                       : mode < 7        ? rng.Next() % 700
                                         : rng.Next() % 0x4000;
        if (mode == 9)  // high word garbage: the 32 and 64 bit tests of the count disagree
          h_ctx.r5.u64 |= uint64_t{rng.Next()} << 32;
        if (mode == 8 && !copy && !fill)
          h_ctx.r3.u64 |= uint64_t{rng.Next()} << 32;  // pointers are used as 32 bit addresses
        CopyContext(p_ctx, h_ctx);

        const auto t0 = std::chrono::steady_clock::now();
        REQUIRE(plain.Call(p_ctx, plain_mem.base, i % 2 ? kCaller : kCode));
        const auto t1 = std::chrono::steady_clock::now();
        REQUIRE(hooked.Call(h_ctx, hooked_mem.base, i % 2 ? kCaller : kCode));
        const auto t2 = std::chrono::steady_clock::now();
        guest_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
        native_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(t2 - t1).count();

        const std::string diff = AbiDiff(h_ctx, p_ctx);
        INFO(diff << " r3 " << std::hex << h_ctx.r3.u64 << " vs " << p_ctx.r3.u64);
        REQUIRE(diff.empty());
        REQUIRE(std::memcmp(hooked_mem.base + kData, plain_mem.base + kData, kDataSize) == 0);
        REQUIRE(std::memcmp(hooked_mem.base + kStack - 64, plain_mem.base + kStack - 64, 64) == 0);
      }
      std::printf("native hook %-14s 4000 cases bit exact%s, guest %.0f us, native %.0f us\n",
                  name.c_str(), decline ? " (declined)" : "", guest_ns / 1e3, native_ns / 1e3);
    }
  }
  CHECK(files > 0);
}
