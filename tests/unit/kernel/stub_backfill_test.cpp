// SPDX-License-Identifier: 0BSD
/**
 * @file        tests/unit/kernel/stub_backfill_test.cpp
 * @brief       Kernel exports that were stubs now keep and return real state
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <string>

#include <rex/kernel/object/module_object.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/title_runtime.h>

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

REX_TEST_CASE("stub backfill: length-only printf, title objects and kernel variables",
              "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    CHECK(c.Kernel("_scprintf", {c.AllocString("ab%dcd"), 1234}) == 8);
    CHECK(static_cast<rex::i32>(c.Kernel("_scprintf", {0})) == -1);
    const u32 args = c.Alloc(4);
    c.Store32(args, 7);
    CHECK(c.Kernel("_vscprintf", {c.AllocString("x%dy"), args}) == 3);
    CHECK(c.Kernel("ObIsTitleObject", {0}) == 1);

    auto& runtime = c.GetRuntime();
    auto module = runtime.GetObjectTable().Get<rex::kernel::ModuleObject>(
        runtime.GetModuleRegistry().FindKernelModule("xboxkrnl.exe").value_or(0));
    REQUIRE(module);
    const u32 base_version = module->GetVariable(0x0157);
    REQUIRE(base_version != 0);
    CHECK(c.Load32(base_version) == 0x00020000);
    CHECK(c.Load32(base_version + 4) == (1888u << 16));
    const u32 bug_check = module->GetVariable(0x00B5);
    REQUIRE(bug_check != 0);
    CHECK(c.Load32(bug_check) == 0);
    CHECK(c.Load32(bug_check + 16) == 0);
  });
}

REX_TEST_CASE("stub backfill: KeSetEventBoostPriority signals and reports no boost",
              "[kernel][threading]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 event = c.Alloc(16);
    c.Kernel("KeInitializeEvent", {event, 0, 0});
    const u32 boosted = c.Alloc(4);
    c.Store32(boosted, 0xDEADBEEF);
    c.Kernel("KeSetEventBoostPriority", {event, boosted});
    CHECK(c.Load32(boosted) == 0);
    CHECK(c.Kernel("KeWaitForSingleObject", {event, 0, 0, 0, c.AllocQuad(0)}) == 0);
    c.Kernel("KeStallExecutionProcessor", {10});
  });
}

REX_TEST_CASE("krnl rest: mutant and completion port queries, Fsc count, symbolic link create",
              "[kernel][stub_backfill]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    REQUIRE(c.Kernel("NtCreateMutant", {handle_ptr, 0, 1}) == 0);
    const u32 mutant = c.Load32(handle_ptr);
    const u32 info = c.Alloc(8);
    REQUIRE(c.Kernel("NtQueryMutant", {mutant, info}) == 0);
    CHECK(c.Load32(info) == 0);  // held once: 1 - 1
    CHECK((c.Load32(info + 4) >> 24) == 1);
    REQUIRE(c.Kernel("NtReleaseMutant", {mutant, 0}) == 0);
    REQUIRE(c.Kernel("NtQueryMutant", {mutant, info}) == 0);
    CHECK(c.Load32(info) == 1);
    CHECK((c.Load32(info + 4) >> 24) == 0);
    CHECK(c.Kernel("NtQueryMutant", {0xF8001230, info}) == 0xC0000008);

    REQUIRE(c.Kernel("NtCreateIoCompletion", {handle_ptr, 0x1F0003, 0, 1}) == 0);
    const u32 port = c.Load32(handle_ptr);
    const u32 depth = c.Alloc(4);
    REQUIRE(c.Kernel("NtQueryIoCompletion", {port, depth}) == 0);
    CHECK(c.Load32(depth) == 0);
    REQUIRE(c.Kernel("NtSetIoCompletion", {port, 11, 22, 0, 33}) == 0);
    REQUIRE(c.Kernel("NtQueryIoCompletion", {port, depth}) == 0);
    CHECK(c.Load32(depth) == 1);

    c.Kernel("FscSetCacheElementCount", {0, 256});
    CHECK(c.Kernel("FscGetCacheElementCount", {0}) == 256);

    const u32 target = c.Alloc(8);
    const std::string_view text = "game:";
    c.Store32(target, static_cast<u32>(text.size() << 16 | (text.size() + 1)));
    c.Store32(target + 4, c.AllocString(text));
    REQUIRE(c.Kernel("NtCreateSymbolicLinkObject",
                     {handle_ptr, c.AllocAttributes("\\??\\backfill:"), target}) == 0);
    CHECK(c.Load32(handle_ptr) != 0);
    CHECK(c.Kernel("NtCreateSymbolicLinkObject",
                   {handle_ptr, c.AllocAttributes("\\??\\backfill:"), target}) == 0xC0000035);
    CHECK(c.Kernel("NtOpenSymbolicLinkObject", {handle_ptr, c.AllocAttributes("backfill:")}) == 0);

    const u32 returned = c.Alloc(4);
    c.Store32(returned, 0xFFFFFFFF);
    CHECK(c.Kernel("NtQueryDirectoryObject", {0, 0, 0, 0, 0, 0, returned}) == 0x8000001A);
    CHECK(c.Load32(returned) == 0);
    CHECK(c.Kernel("XexPcToFileHeader", {0, 0}) == 0);
  });
}
