/**
 * @file        tests/unit/ppc/fpscr_flush_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <rex/ppc/context.h>
#include <rex/ppc/fpu.h>

namespace {

struct RestoreCSR {
  u32 saved = rex::ppc::FPSCRRegister::Platform::GetCSR();
  ~RestoreCSR() { rex::ppc::FPSCRRegister::Platform::SetCSR(saved); }
};

}  // namespace

REX_TEST_CASE("SetFlushMode turns the host flush mode on and off", "[ppc][fpscr]") {
  const RestoreCSR restore;
  rex::ppc::FPSCRRegister fpscr{};
  fpscr.csr = fpscr.GetCSR();
  fpscr.SetFlushMode(false);
  CHECK((fpscr.GetCSR() & rex::ppc::FPSCRRegister::kFlushMask) == 0);
  fpscr.SetFlushMode(true);
  CHECK((fpscr.GetCSR() & rex::ppc::FPSCRRegister::kFlushMask) ==
        rex::ppc::FPSCRRegister::kFlushMask);
  fpscr.SetFlushMode(false);
  CHECK((fpscr.GetCSR() & rex::ppc::FPSCRRegister::kFlushMask) == 0);
}

REX_TEST_CASE("SetFlushMode leaves the other host control bits alone", "[ppc][fpscr]") {
  const RestoreCSR restore;
  rex::ppc::FPSCRRegister fpscr{};
  fpscr.StoreToHost(rex::ppc::kRoundUp);
  const u32 rounding = fpscr.GetCSR() & rex::ppc::FPSCRRegister::kRoundMaskVal;
  fpscr.SetFlushMode(true);
  fpscr.SetFlushMode(false);
  CHECK((fpscr.GetCSR() & rex::ppc::FPSCRRegister::kRoundMaskVal) == rounding);
}

REX_TEST_CASE("SetFlushMode does not write the host word when the mode matches", "[ppc][fpscr]") {
  const RestoreCSR restore;
  rex::ppc::FPSCRRegister fpscr{};
  fpscr.csr = fpscr.GetCSR() & ~static_cast<u32>(rex::ppc::FPSCRRegister::kFlushMask);
  fpscr.SetCSR(fpscr.csr);
  const u32 stale = fpscr.csr ^ rex::ppc::FPSCRRegister::Platform::kExceptionMask;
  fpscr.csr = stale;
  fpscr.SetFlushMode(false);
  CHECK(fpscr.csr == stale);
}

REX_TEST_CASE("SetFlushMode does not write the host word when the mode is already on",
              "[ppc][fpscr]") {
  const RestoreCSR restore;
  rex::ppc::FPSCRRegister fpscr{};
  fpscr.csr = fpscr.GetCSR();
  fpscr.SetFlushMode(true);
  fpscr.csr = fpscr.GetCSR();
  const u32 stale = fpscr.csr ^ rex::ppc::FPSCRRegister::Platform::kExceptionMask;
  fpscr.csr = stale;
  fpscr.SetFlushMode(true);
  CHECK(fpscr.csr == stale);
}

REX_TEST_CASE("SetCSR masks host exceptions while preserving guest control bits", "[ppc][fpscr]") {
  const RestoreCSR restore;
  rex::ppc::FPSCRRegister fpscr{};
  const u32 unsafe = fpscr.GetCSR() ^ rex::ppc::FPSCRRegister::Platform::kExceptionMask;
  const u32 guest_bits = unsafe & rex::ppc::FPSCRRegister::kGuestMask;

  fpscr.SetCSR(unsafe);

  CHECK((fpscr.GetCSR() & rex::ppc::FPSCRRegister::Platform::kExceptionMask) ==
        rex::ppc::FPSCRRegister::Platform::kExceptionsMasked);
  CHECK((fpscr.GetCSR() & rex::ppc::FPSCRRegister::kGuestMask) == guest_bits);
}

REX_TEST_CASE("Singles load and store exactly while the host flushes denormals", "[ppc][fpscr]") {
  const RestoreCSR restore;
  rex::ppc::FPSCRRegister fpscr{};
  fpscr.csr = fpscr.GetCSR();
  fpscr.SetFlushMode(true);
  // Small integers copied through lfs and stfs have the bit patterns of denormal singles.
  for (const u32 bits :
       {0x00000001u, 0x00000019u, 0x00012345u, 0x007FFFFFu, 0x80000001u, 0x807FFFFFu, 0x00800000u,
        0x3F800000u, 0xC2C80000u, 0x00000000u, 0x80000000u, 0x7F800000u}) {
    const volatile u32 in = bits;
    INFO(bits);
    CHECK(rex::ppc::DoubleToSingle(rex::ppc::SingleToDouble(in)) == bits);
  }
  const volatile u32 smallest = 1;
  CHECK(rex::ppc::SingleToDouble(smallest) == 0x1p-149);
  const volatile f64 step_and_a_half = 0x1p-149 * 1.5;
  CHECK(rex::ppc::DoubleToSingle(step_and_a_half) == 2u);  // rounds to even
}
