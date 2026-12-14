/**
 * @file        tests/unit/codegen/fiber_detector_test.cpp
 *
 * @copyright   Copyright (c) 2026 ReXGlue Contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "code_image.h"
#include "rex_test.h"
#include "temp_folder.h"
#include "base/xex_builder.h"

#include <format>
#include <string>
#include <vector>

namespace {

using rex::i16;
using rex::i32;
using rex::u16;
using rex::u32;

constexpr u32 kBlr = 0x4E800020;
constexpr u32 kMflrR12 = 0x7D8802A6;
constexpr u32 kMtlrR12 = 0x7D8803A6;

constexpr u32 Address(u32 index) {
  return rex::test::kCodeImageBase + rex::test::kCodeImageCodeOffset + index * 4;
}

constexpr u32 Branch(u32 from_index, u32 to_index, bool link = false) {
  return 0x48000000u |
         ((static_cast<i32>(to_index) - static_cast<i32>(from_index)) * 4u & 0x03FFFFFCu) |
         (link ? 1u : 0u);
}

constexpr u32 Li(u32 rd, i16 imm) {
  return (14u << 26) | (rd << 21) | static_cast<u16>(imm);
}

constexpr u32 Lwz(u32 rd, u32 ra, i16 disp) {
  return (32u << 26) | (rd << 21) | (ra << 16) | static_cast<u16>(disp);
}

constexpr u32 Stw(u32 rs, u32 ra, i16 disp) {
  return (36u << 26) | (rs << 21) | (ra << 16) | static_cast<u16>(disp);
}

constexpr u32 Ld(u32 rd, u32 ra, i16 disp) {
  return (58u << 26) | (rd << 21) | (ra << 16) | (static_cast<u16>(disp) & 0xFFFCu);
}

constexpr u32 Std(u32 rs, u32 ra, i16 disp) {
  return (62u << 26) | (rs << 21) | (ra << 16) | (static_cast<u16>(disp) & 0xFFFCu);
}

constexpr u32 Mr(u32 ra, u32 rs) {
  return (31u << 26) | (rs << 21) | (ra << 16) | (rs << 11) | (444u << 1);
}

constexpr u32 Cmpw(u32 ra, u32 rb) {
  return (31u << 26) | (ra << 16) | (rb << 11);
}

// kernel_setter_idx != 0: the XDK library shape, which hands the new stack to the kernel's
// stack-pointer setter (r3 = new sp, r5..r7 = stack bounds) with a tail branch instead of writing
// the PCR fields and r1 itself.
void AppendSwitchToFiber(std::vector<u32>& words, u32 kernel_setter_idx = 0) {
  words.push_back(Lwz(11, 13, 0x100));   // lwz r11, 0x100(r13)  (KTHREAD*)
  words.push_back(Lwz(10, 11, 0x164));   // lwz r10, 0x164(r11)  (old fiber_ptr)
  words.push_back(Stw(3, 11, 0x164));    // stw r3,  0x164(r11)  (new fiber_ptr)
  words.push_back(kMflrR12);             // mflr r12
  words.push_back(Stw(12, 10, 0x1C));    // stw r12, 0x1C(r10)
  words.push_back(Std(1, 10, 0x30));     // std r1,  0x30(r10)
  for (u32 r = 14; r <= 31; ++r) {
    words.push_back(Std(r, 10, static_cast<i16>(0x38 + (r - 14) * 8)));
  }
  if (kernel_setter_idx != 0) {
    for (u32 r = 14; r <= 31; ++r) {
      words.push_back(Ld(r, 3, static_cast<i16>(0x38 + (r - 14) * 8)));
    }
    words.push_back(Lwz(12, 3, 0x1C));   // lwz r12, 0x1C(r3)
    words.push_back(kMtlrR12);           // mtlr r12
    words.push_back(Lwz(5, 3, 0x04));    // stack_alloc_base
    words.push_back(Lwz(6, 3, 0x08));    // stack_base
    words.push_back(Lwz(7, 3, 0x0C));    // stack_limit
    words.push_back(Ld(3, 3, 0x30));     // new stack pointer
    words.push_back(Branch(static_cast<u32>(words.size()), kernel_setter_idx));
    return;
  }
  words.push_back(Lwz(9, 3, 0x08));      // stack_base
  words.push_back(Lwz(8, 3, 0x0C));      // stack_limit
  words.push_back(Stw(9, 13, 0x70));     // PCR.stack_base_ptr
  words.push_back(Stw(8, 13, 0x74));     // PCR.stack_end_ptr
  for (u32 r = 14; r <= 31; ++r) {
    words.push_back(Ld(r, 3, static_cast<i16>(0x38 + (r - 14) * 8)));
  }
  words.push_back(Ld(1, 3, 0x30));       // ld r1, 0x30(r3)
  words.push_back(Lwz(12, 3, 0x1C));     // lwz r12, 0x1C(r3)
  words.push_back(kMtlrR12);             // mtlr r12
  words.push_back(kBlr);
}

void AppendConvertThreadToFiber(std::vector<u32>& words, u32 helper_idx) {
  words.push_back(Lwz(11, 13, 0x100));   // KTHREAD*
  words.push_back(Lwz(10, 11, 0x164));   // fiber_ptr
  words.push_back(Li(9, 0x500));         // ERROR_ALREADY_FIBER
  words.push_back(Branch(static_cast<u32>(words.size()), helper_idx, true));
  words.push_back(Lwz(11, 13, 0x100));   // reload KTHREAD* after call
  words.push_back(Lwz(8, 11, 0x5C));     // stack_base
  words.push_back(Lwz(7, 11, 0x60));     // stack_limit
  words.push_back(Lwz(6, 11, 0xD0));     // stack_alloc_base
  words.push_back(Stw(3, 11, 0x164));    // install fiber_ptr
  words.push_back(kBlr);
}

void AppendConvertFiberToThread(std::vector<u32>& words, u32 helper_idx) {
  words.push_back(Lwz(11, 13, 0x100));   // KTHREAD*
  words.push_back(Lwz(10, 11, 0x164));   // fiber_ptr
  words.push_back(Li(9, 0x501));         // ERROR_ALREADY_THREAD
  words.push_back(Li(8, 0));
  words.push_back(Stw(8, 11, 0x164));    // clear fiber_ptr
  words.push_back(Branch(static_cast<u32>(words.size()), helper_idx, true));
  words.push_back(kBlr);
}

void AppendCreateFiber(std::vector<u32>& words, u32 helper_idx) {
  words.push_back(Li(3, 0xA50));         // sizeof(X_FIBER_CONTEXT)
  words.push_back(Branch(static_cast<u32>(words.size()), helper_idx, true));
  words.push_back(Mr(31, 3));            // fiber context ptr
  words.push_back(Branch(static_cast<u32>(words.size()), helper_idx, true));
  words.push_back(Stw(5, 31, 0x00));     // fiber_data
  words.push_back(Stw(6, 31, 0x04));     // stack_alloc_base
  words.push_back(Stw(7, 31, 0x08));     // stack_base
  words.push_back(Stw(8, 31, 0x0C));     // stack_limit
  words.push_back(kBlr);
}

void AppendDeleteFiber(std::vector<u32>& words, u32 helper_idx) {
  words.push_back(Mr(31, 3));            // lpFiber
  words.push_back(Lwz(11, 13, 0x100));   // KTHREAD*
  words.push_back(Lwz(10, 11, 0x164));   // fiber_ptr
  words.push_back(Cmpw(10, 31));         // self-delete check
  words.push_back(Branch(static_cast<u32>(words.size()), helper_idx, true));
  words.push_back(Branch(static_cast<u32>(words.size()), helper_idx, true));
  words.push_back(kBlr);
}

struct FiberImage {
  std::vector<u32> words;
  std::vector<rex::test::PDataEntry> pdata;
  u32 helper_idx = 0;
  u32 convert_to_fiber_idx = 0;
  u32 convert_to_thread_idx = 0;
  u32 create_fiber_idx = 0;
  u32 delete_fiber_idx = 0;
  u32 switch_thunk_idx = 0;
  u32 switch_impl_idx = 0;
  u32 get_current_fiber_idx = 0;
};

FiberImage BuildFullFiberImage(bool include_switch_to_fiber = true, bool kernel_handoff = false) {
  FiberImage img;
  // Index 0..5: xstart calling every fiber routine + leaf helper.
  img.words.resize(10, 0x60000000u);  // filled below once indices are known

  img.helper_idx = static_cast<u32>(img.words.size());
  img.words.push_back(Li(3, 1));
  img.words.push_back(kBlr);
  img.pdata.push_back({Address(img.helper_idx), 2});

  img.convert_to_fiber_idx = static_cast<u32>(img.words.size());
  AppendConvertThreadToFiber(img.words, img.helper_idx);
  img.pdata.push_back({Address(img.convert_to_fiber_idx),
                       static_cast<u32>(img.words.size()) - img.convert_to_fiber_idx});

  img.convert_to_thread_idx = static_cast<u32>(img.words.size());
  AppendConvertFiberToThread(img.words, img.helper_idx);
  img.pdata.push_back({Address(img.convert_to_thread_idx),
                       static_cast<u32>(img.words.size()) - img.convert_to_thread_idx});

  img.create_fiber_idx = static_cast<u32>(img.words.size());
  AppendCreateFiber(img.words, img.helper_idx);
  img.pdata.push_back({Address(img.create_fiber_idx),
                       static_cast<u32>(img.words.size()) - img.create_fiber_idx});

  img.delete_fiber_idx = static_cast<u32>(img.words.size());
  AppendDeleteFiber(img.words, img.helper_idx);
  img.pdata.push_back({Address(img.delete_fiber_idx),
                       static_cast<u32>(img.words.size()) - img.delete_fiber_idx});

  // Leaf GetCurrentFiber: reads 0x100(r13) and 0x164(kthread), 0 calls -> must NOT match DeleteFiber.
  img.get_current_fiber_idx = static_cast<u32>(img.words.size());
  img.words.push_back(Lwz(3, 13, 0x100));
  img.words.push_back(Lwz(3, 3, 0x164));
  img.words.push_back(kBlr);
  img.pdata.push_back({Address(img.get_current_fiber_idx), 3});

  // Lone tail-branch thunk (in PDATA) branching to SwitchToFiber, which has no PDATA entry of its own.
  img.switch_thunk_idx = static_cast<u32>(img.words.size());
  img.words.push_back(0);  // patched below
  img.pdata.push_back({Address(img.switch_thunk_idx), 1});

  // Null separator between thunk and out-of-PDATA SwitchToFiber implementation.
  img.words.push_back(0);
  img.switch_impl_idx = static_cast<u32>(img.words.size());
  if (include_switch_to_fiber) {
    AppendSwitchToFiber(img.words, kernel_handoff ? img.helper_idx : 0);
  } else {
    // Plain non-fiber function (only saves r14..r31 without restoring or touching PCR stack).
    img.words.push_back(Lwz(11, 13, 0x100));
    img.words.push_back(kMflrR12);
    for (u32 r = 14; r <= 31; ++r) {
      img.words.push_back(Std(r, 3, static_cast<i16>(0x38 + (r - 14) * 8)));
    }
    img.words.push_back(kBlr);
  }
  img.words[img.switch_thunk_idx] = Branch(img.switch_thunk_idx, img.switch_impl_idx, false);

  // Fill xstart (index 0..9).
  img.words[0] = Branch(0, img.convert_to_fiber_idx, true);
  img.words[1] = Branch(1, img.create_fiber_idx, true);
  img.words[2] = Branch(2, img.switch_thunk_idx, true);
  img.words[3] = Branch(3, img.get_current_fiber_idx, true);
  img.words[4] = Branch(4, img.delete_fiber_idx, true);
  img.words[5] = Branch(5, img.convert_to_thread_idx, true);
  img.words[6] = kBlr;
  img.pdata.insert(img.pdata.begin(), {Address(0), 7});

  return img;
}

std::string GenerateTree(const FiberImage& img, std::string_view manifest = {}) {
  rex::test::TempFolder folder;
  const auto result =
      rex::test::GenerateFromImage(folder, rex::test::BuildCodeImage(img.words, img.pdata), manifest);
  INFO((result ? std::string() : result.error().message));
  REQUIRE(result);
  return rex::test::ReadGeneratedTree(folder.path / "generated" / "entry");
}

}  // namespace

REX_TEST_CASE("All five XAPI fiber routines are auto-detected and shimmed without config",
              "[codegen][fiber]") {
  const auto img = BuildFullFiberImage(true);
  const auto tree = GenerateTree(img);

  CHECK(tree.find("rexshim_ConvertThreadToFiber(ctx, base);") != std::string::npos);
  CHECK(tree.find("rexshim_ConvertFiberToThread(ctx, base);") != std::string::npos);
  CHECK(tree.find("rexshim_CreateFiber(ctx, base);") != std::string::npos);
  CHECK(tree.find("rexshim_DeleteFiber(ctx, base);") != std::string::npos);
  CHECK(tree.find("rexshim_SwitchToFiber(ctx, base);") != std::string::npos);

  // Shimmed functions must not emit recompiled bodies, while GetCurrentFiber stays a normal sub.
  CHECK(tree.find(std::format("DEFINE_REX_FUNC(sub_{:08X})", Address(img.switch_impl_idx))) ==
        std::string::npos);
  CHECK(tree.find(std::format("DEFINE_REX_FUNC(sub_{:08X})", Address(img.get_current_fiber_idx))) !=
        std::string::npos);
}

REX_TEST_CASE("SwitchToFiber that hands the new stack to the kernel is auto-detected",
              "[codegen][fiber]") {
  const auto img = BuildFullFiberImage(true, true);
  const auto tree = GenerateTree(img);

  CHECK(tree.find("rexshim_SwitchToFiber(ctx, base);") != std::string::npos);
  CHECK(tree.find("rexshim_ConvertThreadToFiber(ctx, base);") != std::string::npos);
  CHECK(tree.find("rexshim_ConvertFiberToThread(ctx, base);") != std::string::npos);
  CHECK(tree.find("rexshim_CreateFiber(ctx, base);") != std::string::npos);
  CHECK(tree.find("rexshim_DeleteFiber(ctx, base);") != std::string::npos);
  CHECK(tree.find(std::format("DEFINE_REX_FUNC(sub_{:08X})", Address(img.switch_impl_idx))) ==
        std::string::npos);
}

REX_TEST_CASE("auto_detect_fiber_shims = false disables fiber shim auto-detection",
              "[codegen][fiber]") {
  const auto img = BuildFullFiberImage(true);
  const auto tree = GenerateTree(img, "auto_detect_fiber_shims = false\n");

  CHECK(tree.find("rexshim_SwitchToFiber") == std::string::npos);
  CHECK(tree.find("rexshim_ConvertThreadToFiber") == std::string::npos);
  CHECK(tree.find("rexshim_ConvertFiberToThread") == std::string::npos);
  CHECK(tree.find("rexshim_CreateFiber") == std::string::npos);
  CHECK(tree.find("rexshim_DeleteFiber") == std::string::npos);
  CHECK(tree.find(std::format("DEFINE_REX_FUNC(sub_{:08X})", Address(img.switch_impl_idx))) !=
        std::string::npos);
}

REX_TEST_CASE("Explicit [shim] entry overrides auto-detected fiber shim address",
              "[codegen][fiber]") {
  const auto img = BuildFullFiberImage(true);
  const auto manifest = std::format("[shim]\nSwitchToFiber = 0x{:08X}\n", Address(img.switch_thunk_idx));
  const auto tree = GenerateTree(img, manifest);

  // Thunk is bound as rexshim_SwitchToFiber (override), impl stays a regular sub_.
  CHECK(tree.find("rexshim_SwitchToFiber(ctx, base);") != std::string::npos);
  CHECK(tree.find(std::format("DEFINE_REX_FUNC(sub_{:08X})", Address(img.switch_thunk_idx))) ==
        std::string::npos);
  CHECK(tree.find(std::format("DEFINE_REX_FUNC(sub_{:08X})", Address(img.switch_impl_idx))) !=
        std::string::npos);
  // The other 4 routines are still auto-detected.
  CHECK(tree.find("rexshim_ConvertThreadToFiber(ctx, base);") != std::string::npos);
  CHECK(tree.find("rexshim_ConvertFiberToThread(ctx, base);") != std::string::npos);
  CHECK(tree.find("rexshim_CreateFiber(ctx, base);") != std::string::npos);
  CHECK(tree.find("rexshim_DeleteFiber(ctx, base);") != std::string::npos);
}

REX_TEST_CASE("Binaries without SwitchToFiber emit no auto-detected fiber shims",
              "[codegen][fiber]") {
  const auto img = BuildFullFiberImage(false);
  const auto tree = GenerateTree(img);

  CHECK(tree.find("rexshim_SwitchToFiber") == std::string::npos);
  CHECK(tree.find("rexshim_ConvertThreadToFiber") == std::string::npos);
  CHECK(tree.find("rexshim_ConvertFiberToThread") == std::string::npos);
  CHECK(tree.find("rexshim_CreateFiber") == std::string::npos);
  CHECK(tree.find("rexshim_DeleteFiber") == std::string::npos);
}

REX_TEST_CASE("Ambiguous duplicate SwitchToFiber candidates skip fiber auto-detection",
              "[codegen][fiber]") {
  auto img = BuildFullFiberImage(true);
  img.words.push_back(0);
  const u32 dup_idx = static_cast<u32>(img.words.size());
  AppendSwitchToFiber(img.words);
  img.pdata.push_back({Address(dup_idx), static_cast<u32>(img.words.size()) - dup_idx});

  const auto tree = GenerateTree(img);
  CHECK(tree.find("rexshim_SwitchToFiber") == std::string::npos);
  CHECK(tree.find("rexshim_ConvertThreadToFiber") == std::string::npos);
}
