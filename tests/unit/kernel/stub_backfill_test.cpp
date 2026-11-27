/**
 * @file        tests/unit/kernel/stub_backfill_test.cpp
 * @brief       Kernel exports that were stubs now keep and return real state
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <string>

#include "kernel_fixture.h"

using rex::test::Caller;
using rex::test::KernelFixture;

REX_TEST_CASE("stub backfill: ducker settings use f1 and round-trip independently",
              "[kernel][audio]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const char* names[] = {"DuckerLevel", "DuckerThreshold", "DuckerAttackTime",
                           "DuckerReleaseTime", "DuckerHoldTime"};
    auto& ctx = c.GetContext();
    for (int i = 0; i < 5; ++i) {
      ctx.f1.f64 = 0.25 * (i + 1);
      CHECK(c.Kernel(std::string("XAudioSet") + names[i]) == 0);
    }
    for (int i = 0; i < 5; ++i) {
      CAPTURE(names[i]);
      ctx.f1.f64 = -1.0;
      CHECK(c.Kernel(std::string("XAudioGet") + names[i]) == 0);
      CHECK(ctx.f1.f64 == 0.25 * (i + 1));
    }
    CHECK(c.Kernel("XAudioEnableDucker", {1}) == 0);
    CHECK(c.Kernel("XAudioIsDuckerEnabled") == 1);
    CHECK(c.Kernel("XAudioEnableDucker", {0}) == 0);
    CHECK(c.Kernel("XAudioIsDuckerEnabled") == 0);
  });
}

REX_TEST_CASE("stub backfill: speaker configuration setters feed the getter", "[kernel][audio]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 out = c.Alloc(4);
    CHECK(c.Kernel("XAudioSetSpeakerConfig", {0x00020002}) == 0);
    CHECK(c.Kernel("XAudioGetSpeakerConfig", {out}) == 0);
    CHECK(c.Load32(out) == 0x00020002);
    CHECK(c.Kernel("XAudioOverrideSpeakerConfig", {0x00010001}) == 0);
    CHECK(c.Kernel("XAudioGetSpeakerConfig", {out}) == 0);
    CHECK(c.Load32(out) == 0x00010001);
    CHECK(c.Kernel("XAudioSetSpeakerConfig", {0}) == 0);  // back to the APU-derived value
  });
}

REX_TEST_CASE("stub backfill: MEC client registration writes a handle", "[kernel][audio]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = c.Alloc(4);
    CHECK(c.Kernel("XAudioRegisterRenderDriverMECClient", {0, handle}) == 0);
    CHECK(c.Load32(handle) == 1);
  });
}
