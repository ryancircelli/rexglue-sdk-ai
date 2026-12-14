/**
 * @file        codegen/fiber_detector.cpp
 * @brief       Auto-detection of Xbox 360 XAPI fiber routines for host fiber shimming
 *
 * @copyright   Copyright (c) 2026 ReXGlue Contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "fiber_detector.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdlib>
#include <unordered_set>
#include <vector>

#include "codegen_categories.h"
#include "codegen_context.h"
#include "function_graph.h"
#include "ppc/instruction.h"
#include <rex/kernel/types/thread.h>
#include <rex/logging/log_category.h>

namespace rex::codegen {

namespace {

using rex::codegen::detail::Instruction;
using rex::codegen::detail::Opcode;

constexpr i32 kPcrStackBaseOffset = static_cast<i32>(offsetof(rex::kernel::X_KPCR, stack_base_ptr));
constexpr i32 kPcrStackEndOffset = static_cast<i32>(offsetof(rex::kernel::X_KPCR, stack_end_ptr));
constexpr i32 kPcrCurrentThreadOffset =
    static_cast<i32>(offsetof(rex::kernel::X_KPCR, prcb_data) +
                     offsetof(rex::kernel::X_KPRCB, current_thread));
constexpr i32 kThreadStackBaseOffset =
    static_cast<i32>(offsetof(rex::kernel::X_KTHREAD, stack_base));
constexpr i32 kThreadStackLimitOffset =
    static_cast<i32>(offsetof(rex::kernel::X_KTHREAD, stack_limit));
constexpr i32 kThreadStackAllocOffset =
    static_cast<i32>(offsetof(rex::kernel::X_KTHREAD, stack_alloc_base));
constexpr i32 kThreadFiberPtrOffset =
    static_cast<i32>(offsetof(rex::kernel::X_KTHREAD, fiber_ptr));
constexpr i32 kFiberContextSize = static_cast<i32>(sizeof(rex::kernel::X_FIBER_CONTEXT));

static_assert(kPcrStackBaseOffset == 0x70);
static_assert(kPcrStackEndOffset == 0x74);
static_assert(kPcrCurrentThreadOffset == 0x100);
static_assert(kThreadStackBaseOffset == 0x5C);
static_assert(kThreadStackLimitOffset == 0x60);
static_assert(kThreadStackAllocOffset == 0xD0);
static_assert(kThreadFiberPtrOffset == 0x164);
static_assert(kFiberContextSize == 0xA50);

constexpr i32 kErrorAlreadyFiber = 0x500;   // Win32 ERROR_ALREADY_FIBER
constexpr i32 kErrorAlreadyThread = 0x501;  // Win32 ERROR_ALREADY_THREAD
constexpr u32 kVolatileGprMask = 0x1FF8u;   // r3..r12 clobbered across calls
constexpr u32 kFiberClusterWindow = 0x400;

struct FiberFeatures {
  bool loads_kthread = false;
  bool reads_fiber_ptr = false;
  bool writes_fiber_ptr = false;
  bool writes_pcr_stack_base = false;
  bool writes_pcr_stack_end = false;
  bool reads_kthread_stack_base = false;
  bool reads_kthread_stack_limit = false;
  bool reads_kthread_stack_alloc = false;
  bool loads_err_already_fiber = false;
  bool loads_err_already_thread = false;
  bool loads_fiber_ctx_size = false;
  bool compares_fiber_ptr_with_arg0 = false;
  bool saves_sp_to_mem = false;
  bool restores_sp_from_mem = false;
  bool has_mflr = false;
  bool has_mtlr = false;
  u32 saved_nv_gprs = 0;
  u32 restored_nv_gprs = 0;
  int max_fiber_header_stores = 0;
  size_t call_count = 0;
};

bool HasBit(u32 mask, u32 reg) {
  return reg < 32 && ((mask >> reg) & 1u) != 0;
}

FiberFeatures AnalyzeFunctionFeatures(const FunctionNode& node) {
  FiberFeatures f;
  f.call_count = node.GetCalls().size() + node.GetTailCalls().size();

  u32 pcr_regs = 1u << 13;
  u32 kthread_regs = 0;
  u32 fiber_ptr_regs = 0;
  u32 arg0_regs = 1u << 3;
  std::array<u8, 32> header_stores_by_base{};

  auto clear_reg = [&](u32 reg) {
    if (reg >= 32)
      return;
    const u32 bit = 1u << reg;
    if (reg != 13)
      pcr_regs &= ~bit;
    kthread_regs &= ~bit;
    fiber_ptr_regs &= ~bit;
    arg0_regs &= ~bit;
  };

  for (const Instruction* insn : node.GetInstructions()) {
    const u32 word = static_cast<u32>(insn->code);
    const u32 primary = word >> 26;

    if (insn->opcode == Opcode::mflr) {
      f.has_mflr = true;
      clear_reg((word >> 21) & 31);
      continue;
    }
    if (insn->opcode == Opcode::mtlr) {
      f.has_mtlr = true;
      continue;
    }

    if (insn->IsCall()) {
      pcr_regs &= ~kVolatileGprMask;
      kthread_regs &= ~kVolatileGprMask;
      fiber_ptr_regs &= ~kVolatileGprMask;
      arg0_regs &= ~kVolatileGprMask;
      continue;
    }

    // mr rA, rS (or rA, rS, rS)
    if (primary == 31 && ((word >> 1) & 0x3FF) == 444) {
      const u32 rs = (word >> 21) & 31;
      const u32 ra = (word >> 16) & 31;
      const u32 rb = (word >> 11) & 31;
      if (rs == rb) {
        const bool is_pcr = HasBit(pcr_regs, rs);
        const bool is_kt = HasBit(kthread_regs, rs);
        const bool is_fp = HasBit(fiber_ptr_regs, rs);
        const bool is_arg0 = HasBit(arg0_regs, rs);
        clear_reg(ra);
        if (is_pcr)
          pcr_regs |= 1u << ra;
        if (is_kt)
          kthread_regs |= 1u << ra;
        if (is_fp)
          fiber_ptr_regs |= 1u << ra;
        if (is_arg0)
          arg0_regs |= 1u << ra;
        continue;
      }
    }

    // cmp / cmpl (register-register comparison)
    if (primary == 31) {
      const u32 xo = (word >> 1) & 0x3FF;
      if (xo == 0 || xo == 32) {
        const u32 ra = (word >> 16) & 31;
        const u32 rb = (word >> 11) & 31;
        if ((HasBit(fiber_ptr_regs, ra) && HasBit(arg0_regs, rb)) ||
            (HasBit(fiber_ptr_regs, rb) && HasBit(arg0_regs, ra))) {
          f.compares_fiber_ptr_with_arg0 = true;
        }
        continue;
      }
    }

    // addi / li (primary 14)
    if (primary == 14) {
      const u32 rd = (word >> 21) & 31;
      const u32 ra = (word >> 16) & 31;
      const i32 simm = static_cast<i16>(word & 0xFFFF);
      if (ra == 0) {
        if (simm == kErrorAlreadyFiber)
          f.loads_err_already_fiber = true;
        if (simm == kErrorAlreadyThread)
          f.loads_err_already_thread = true;
        if (simm == kFiberContextSize)
          f.loads_fiber_ctx_size = true;
      }
      clear_reg(rd);
      continue;
    }

    // lwz rD, d(rA) (primary 32)
    if (primary == 32) {
      const u32 rd = (word >> 21) & 31;
      const u32 ra = (word >> 16) & 31;
      const i32 disp = static_cast<i16>(word & 0xFFFF);

      const bool from_pcr = HasBit(pcr_regs, ra);
      const bool from_kt = HasBit(kthread_regs, ra);

      if (ra != 0 && ra != 1) {
        if (rd >= 14)
          f.restored_nv_gprs |= 1u << rd;
        if (rd == 1)
          f.restores_sp_from_mem = true;
      }

      clear_reg(rd);

      if (from_pcr && disp == kPcrCurrentThreadOffset) {
        f.loads_kthread = true;
        kthread_regs |= 1u << rd;
      } else if (from_kt) {
        if (disp == kThreadFiberPtrOffset) {
          f.reads_fiber_ptr = true;
          fiber_ptr_regs |= 1u << rd;
        } else if (disp == kThreadStackBaseOffset) {
          f.reads_kthread_stack_base = true;
        } else if (disp == kThreadStackLimitOffset) {
          f.reads_kthread_stack_limit = true;
        } else if (disp == kThreadStackAllocOffset) {
          f.reads_kthread_stack_alloc = true;
        }
      }
      continue;
    }

    // stw rS, d(rA) (primary 36)
    if (primary == 36) {
      const u32 rs = (word >> 21) & 31;
      const u32 ra = (word >> 16) & 31;
      const i32 disp = static_cast<i16>(word & 0xFFFF);

      if (ra != 0 && ra != 1) {
        if (rs >= 14)
          f.saved_nv_gprs |= 1u << rs;
        if (rs == 1)
          f.saves_sp_to_mem = true;
      }

      if (HasBit(pcr_regs, ra)) {
        if (disp == kPcrStackBaseOffset)
          f.writes_pcr_stack_base = true;
        else if (disp == kPcrStackEndOffset)
          f.writes_pcr_stack_end = true;
      } else if (HasBit(kthread_regs, ra)) {
        if (disp == kThreadFiberPtrOffset)
          f.writes_fiber_ptr = true;
      } else if (ra != 0 && ra != 1 && (disp == 0x00 || disp == 0x04 || disp == 0x08 || disp == 0x0C)) {
        header_stores_by_base[ra] |= static_cast<u8>(1u << (disp / 4));
      }
      continue;
    }

    // ld rD, ds(rA) (primary 58, XO == 0)
    if (primary == 58 && (word & 3) == 0) {
      const u32 rd = (word >> 21) & 31;
      const u32 ra = (word >> 16) & 31;
      if (ra != 0 && ra != 1) {
        if (rd >= 14)
          f.restored_nv_gprs |= 1u << rd;
        if (rd == 1)
          f.restores_sp_from_mem = true;
      }
      clear_reg(rd);
      continue;
    }

    // std rS, ds(rA) (primary 62, XO == 0)
    if (primary == 62 && (word & 3) == 0) {
      const u32 rs = (word >> 21) & 31;
      const u32 ra = (word >> 16) & 31;
      if (ra != 0 && ra != 1) {
        if (rs >= 14)
          f.saved_nv_gprs |= 1u << rs;
        if (rs == 1)
          f.saves_sp_to_mem = true;
      }
      continue;
    }

    // Any other instruction that writes GPRs clears tracked tags on its destination registers.
    const u32 defs = detail::GetRegisterEffects(*insn).gpr_def;
    if (defs != 0) {
      pcr_regs &= ~(defs & ~(1u << 13));
      kthread_regs &= ~defs;
      fiber_ptr_regs &= ~defs;
      arg0_regs &= ~defs;
    }
  }

  for (u8 mask : header_stores_by_base) {
    f.max_fiber_header_stores = std::max(f.max_fiber_header_stores, std::popcount(mask));
  }

  return f;
}

bool IsSwitchToFiber(const FiberFeatures& f) {
  // The stack switch itself is not required: a routine may write the PCR stack bounds and reload
  // r1 directly, or (as the XDK library does) load the new stack pointer into r3 and tail-branch to
  // the kernel's stack-pointer setter. Swapping KTHREAD.fiber_ptr while spilling and reloading the
  // full nonvolatile GPR set is the signature.
  return f.loads_kthread && f.reads_fiber_ptr && f.writes_fiber_ptr &&
         std::popcount(f.saved_nv_gprs) >= 16 && std::popcount(f.restored_nv_gprs) >= 16 &&
         f.saves_sp_to_mem && f.has_mflr && f.has_mtlr;
}

bool IsConvertThreadToFiber(const FiberFeatures& f) {
  const int stack_reads = int(f.reads_kthread_stack_base) + int(f.reads_kthread_stack_limit) +
                          int(f.reads_kthread_stack_alloc);
  return f.loads_kthread && f.reads_fiber_ptr && f.writes_fiber_ptr && f.loads_err_already_fiber &&
         !f.loads_err_already_thread && !f.writes_pcr_stack_base && !f.writes_pcr_stack_end &&
         stack_reads >= 2;
}

bool IsConvertFiberToThread(const FiberFeatures& f) {
  return f.loads_kthread && f.reads_fiber_ptr && f.writes_fiber_ptr && f.loads_err_already_thread &&
         !f.loads_err_already_fiber && !f.writes_pcr_stack_base && !f.writes_pcr_stack_end;
}

bool IsDeleteFiber(const FiberFeatures& f) {
  return f.loads_kthread && f.reads_fiber_ptr && f.compares_fiber_ptr_with_arg0 &&
         !f.loads_err_already_fiber && !f.loads_err_already_thread && !f.writes_pcr_stack_base &&
         !f.writes_pcr_stack_end && f.call_count >= 2;
}

bool IsCreateFiber(const FiberFeatures& f) {
  return f.loads_fiber_ctx_size && !f.reads_fiber_ptr && !f.writes_fiber_ptr &&
         !f.writes_pcr_stack_base && !f.writes_pcr_stack_end && f.max_fiber_header_stores >= 3 &&
         f.call_count >= 2;
}

bool IsNearAny(u32 addr, const std::vector<u32>& anchors, u32 window) {
  for (u32 anchor : anchors) {
    const u32 dist = addr >= anchor ? (addr - anchor) : (anchor - addr);
    if (dist <= window) {
      return true;
    }
  }
  return false;
}

}  // namespace

std::unordered_map<std::string, u32> DetectFiberShims(const FunctionGraph& graph) {
  std::unordered_map<std::string, u32> detected;

  struct Candidate {
    u32 addr;
    FiberFeatures features;
  };
  std::vector<Candidate> candidates;
  candidates.reserve(graph.GetFunctionCount());

  std::vector<u32> switch_matches;
  for (const auto& [addr, node] : graph.GetFunctions()) {
    if (!node || node->IsImport() || node->GetMillicode() || node->GetBlocks().empty()) {
      continue;
    }
    auto features = AnalyzeFunctionFeatures(*node);
    if (IsSwitchToFiber(features)) {
      switch_matches.push_back(addr);
    }
    candidates.push_back({addr, features});
  }

  // Only emit XAPI fiber bindings when SwitchToFiber is uniquely identified.
  if (switch_matches.size() != 1) {
    if (switch_matches.size() > 1) {
      REXCG_DEBUG("FiberDetector: {} SwitchToFiber candidates found, skipping auto-detection",
                  switch_matches.size());
    }
    return detected;
  }

  const u32 switch_addr = switch_matches.front();
  detected["SwitchToFiber"] = switch_addr;
  std::unordered_set<u32> claimed{switch_addr};

  std::vector<u32> convert_to_fiber;
  std::vector<u32> convert_to_thread;
  std::vector<u32> delete_fiber;
  std::vector<u32> create_fiber;

  for (const auto& [addr, f] : candidates) {
    if (claimed.contains(addr))
      continue;
    if (IsConvertThreadToFiber(f))
      convert_to_fiber.push_back(addr);
    if (IsConvertFiberToThread(f))
      convert_to_thread.push_back(addr);
    if (IsDeleteFiber(f))
      delete_fiber.push_back(addr);
    if (IsCreateFiber(f))
      create_fiber.push_back(addr);
  }

  std::vector<u32> anchors{switch_addr};
  auto record_unique = [&](const char* name, const std::vector<u32>& matches) {
    if (matches.size() == 1 && !claimed.contains(matches.front())) {
      detected[name] = matches.front();
      claimed.insert(matches.front());
      anchors.push_back(matches.front());
    } else if (matches.size() > 1) {
      REXCG_DEBUG("FiberDetector: {} ambiguous candidates for {}, skipping", matches.size(), name);
    }
  };

  record_unique("ConvertThreadToFiber", convert_to_fiber);
  record_unique("ConvertFiberToThread", convert_to_thread);
  record_unique("DeleteFiber", delete_fiber);

  if (create_fiber.size() == 1 && !claimed.contains(create_fiber.front())) {
    detected["CreateFiber"] = create_fiber.front();
    claimed.insert(create_fiber.front());
  } else if (create_fiber.size() > 1) {
    std::vector<u32> nearby;
    for (u32 addr : create_fiber) {
      if (!claimed.contains(addr) && IsNearAny(addr, anchors, kFiberClusterWindow)) {
        nearby.push_back(addr);
      }
    }
    if (nearby.size() == 1) {
      detected["CreateFiber"] = nearby.front();
      claimed.insert(nearby.front());
    } else {
      REXCG_DEBUG("FiberDetector: {} ambiguous candidates for CreateFiber, skipping",
                  create_fiber.size());
    }
  }

  return detected;
}

void DetectAndRecordFiberShims(CodegenContext& ctx) {
  if (!ctx.GetConfig().auto_detect_fiber_shims) {
    return;
  }

  auto detected = DetectFiberShims(ctx.graph);
  if (detected.empty()) {
    return;
  }

  const auto& explicit_shims = ctx.GetConfig().shim_functions;
  std::unordered_set<u32> explicit_addrs;
  for (const auto& [name, addr] : explicit_shims) {
    explicit_addrs.insert(addr);
  }

  auto& out = ctx.GetAnalysisState().detected_shims;
  for (const auto& [name, addr] : detected) {
    if (explicit_shims.contains(name) || explicit_addrs.contains(addr)) {
      REXCG_TRACE("FiberDetector: {} at 0x{:08X} overridden by explicit [shim] config", name, addr);
      continue;
    }
    REXCG_DEBUG("FiberDetector: auto-detected {} at 0x{:08X}", name, addr);
    out[name] = addr;
  }
}

}  // namespace rex::codegen
