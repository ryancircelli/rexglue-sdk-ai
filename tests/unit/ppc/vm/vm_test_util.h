/**
 * @file        tests/unit/ppc/vm/vm_test_util.h
 *
 * @copyright   Copyright (c) 2026 ryancircelli
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <sys/mman.h>

#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include <rex/ppc/context.h>
#include <rex/ppc/fpu.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/ppc/vmx.h>
#include <rex/ppc/vm/vm.h>

// The load and store macros the recompiler writes into a project header, without the physical
// alias fix-up (tests never touch 0xE0000000).
#define REX_RAW_ADDR(x) (base + static_cast<u32>(x))
#define REX_LOAD_U8(x) (*reinterpret_cast<volatile u8*>(base + static_cast<u32>(x)))
#define REX_LOAD_U16(x) \
  __builtin_bswap16(*reinterpret_cast<volatile u16*>(base + static_cast<u32>(x)))
#define REX_LOAD_U32(x) \
  __builtin_bswap32(*reinterpret_cast<volatile u32*>(base + static_cast<u32>(x)))
#define REX_LOAD_U64(x) \
  __builtin_bswap64(*reinterpret_cast<volatile u64*>(base + static_cast<u32>(x)))
#define REX_STORE_U8(x, y) (*reinterpret_cast<volatile u8*>(base + static_cast<u32>(x)) = (y))
#define REX_STORE_U16(x, y) \
  (*reinterpret_cast<volatile u16*>(base + static_cast<u32>(x)) = __builtin_bswap16(y))
#define REX_STORE_U32(x, y) \
  (*reinterpret_cast<volatile u32*>(base + static_cast<u32>(x)) = __builtin_bswap32(y))
#define REX_STORE_U64(x, y) \
  (*reinterpret_cast<volatile u64*>(base + static_cast<u32>(x)) = __builtin_bswap64(y))

namespace vmtest {

using ::kVectorMaskL;

/** Guest address space backed by lazily committed anonymous memory. */
struct GuestMemory {
  static constexpr size_t kSize = size_t{128} << 20;
  uint8_t* base;
  GuestMemory() {
    base = static_cast<uint8_t*>(
        mmap(nullptr, kSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0));
  }
  ~GuestMemory() { munmap(base, kSize); }
  GuestMemory(const GuestMemory&) = delete;
  GuestMemory& operator=(const GuestMemory&) = delete;
  void Put32(uint32_t ea, uint32_t v) {
    v = std::byteswap(v);
    std::memcpy(base + ea, &v, 4);
  }
  void Put16(uint32_t ea, uint16_t v) {
    v = std::byteswap(v);
    std::memcpy(base + ea, &v, 2);
  }
  void PutF(uint32_t ea, float f) { Put32(ea, std::bit_cast<uint32_t>(f)); }
  uint32_t Get32(uint32_t ea) const {
    uint32_t v;
    std::memcpy(&v, base + ea, 4);
    return std::byteswap(v);
  }
};

struct Rng {
  uint32_t s;
  uint32_t Next() {
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s;
  }
  float Unit() { return static_cast<float>(Next() >> 8) / 16777216.0f; }  // [0, 1)
};

inline PPCRegister& Gpr(PPCContext& c, unsigned n) {
  return reinterpret_cast<PPCRegister*>(&c)[n == 3 ? 0 : n < 3 ? n + 1 : n];
}
inline PPCRegister& Fpr(PPCContext& c, unsigned n) {
  return (&c.f0)[n];
}
inline PPCVRegister& Vr(PPCContext& c, unsigned n) {
  return (&c.v0)[n];
}

/** Copies a context byte for byte, so padding matches too. */
inline void CopyContext(PPCContext& dst, const PPCContext& src) {
  std::memcpy(&dst, &src, sizeof(dst));
}

/** Returns "" if the architected state matches, else the first differing register. */
inline std::string DiffContexts(PPCContext& a, PPCContext& b) {
  char buf[160];
  for (unsigned i = 0; i < 32; ++i)
    if (Gpr(a, i).u64 != Gpr(b, i).u64) {
      std::snprintf(buf, sizeof(buf), "r%u %016llx != %016llx", i,
                    (unsigned long long)Gpr(a, i).u64, (unsigned long long)Gpr(b, i).u64);
      return buf;
    }
  for (unsigned i = 0; i < 32; ++i)
    if (Fpr(a, i).u64 != Fpr(b, i).u64) {
      std::snprintf(buf, sizeof(buf), "f%u %016llx != %016llx", i,
                    (unsigned long long)Fpr(a, i).u64, (unsigned long long)Fpr(b, i).u64);
      return buf;
    }
  for (unsigned i = 0; i < 128; ++i)
    if (std::memcmp(&Vr(a, i), &Vr(b, i), 16) != 0) {
      std::snprintf(buf, sizeof(buf), "v%u %016llx%016llx != %016llx%016llx", i,
                    (unsigned long long)Vr(a, i).u64[1], (unsigned long long)Vr(a, i).u64[0],
                    (unsigned long long)Vr(b, i).u64[1], (unsigned long long)Vr(b, i).u64[0]);
      return buf;
    }
  for (unsigned i = 0; i < 8; ++i)
    if ((&a.cr0)[i].GetRaw() != (&b.cr0)[i].GetRaw())
      return "cr" + std::to_string(i);
  if (a.lr != b.lr)
    return "lr";
  if (a.ctr.u64 != b.ctr.u64)
    return "ctr";
  if (a.xer.so != b.xer.so || a.xer.ov != b.xer.ov || a.xer.ca != b.xer.ca)
    return "xer";
  if (a.reserved.u64 != b.reserved.u64)
    return "reserved";
  if (a.msr != b.msr)
    return "msr";
  if (a.fpscr.csr != b.fpscr.csr)
    return "fpscr";
  if (a.vscr.sat != b.vscr.sat || a.vscr.nj != b.vscr.nj)
    return "vscr";
  return "";
}

}  // namespace vmtest
