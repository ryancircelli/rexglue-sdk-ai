#include "ppc/instruction.h"
#include "ppc/disasm.h"
#include "ppc/opcode.h"
#include "builder/builder_context.h"
#include "builder.h"
#include "mmio_analysis.h"
#include "stack_forwarding.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <charconv>
#include <cstring>
#include <iterator>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <unordered_set>

#include <format>

#include <rex/assert.h>
#include "binary_view.h"
#include "function_graph.h"
#include "parallel.h"
#include <rex/logging/log_category.h>
#include "codegen_categories.h"
#include <rex/memory/endian.h>

#include <dis-asm.h>
#include <ppc-inst.h>
#include <ppc.h>

using rex::codegen::detail::Disassemble;
using rex::codegen::detail::ResolveID;

namespace {

// A store another thread can see: any st* except the reservation stores and the ones whose base is
// r1 (the stack). Indexed forms carry an x in their name and take the base from rA, or from rB when
// rA is r0.
bool IsSharedStore(const ppc_insn& insn) {
  const std::string_view name = insn.opcode->name;
  if (!name.starts_with("st") || name.ends_with("cx.")) {
    return false;
  }
  const bool indexed = name.find('x') != std::string_view::npos;
  const u32 base = indexed ? (insn.operands[1] != 0 ? insn.operands[1] : insn.operands[2])
                           : insn.operands[2];
  return base != 1;
}

bool EndsStraightRun(const ppc_insn& insn) {
  const std::string_view name = insn.opcode->name;
  return name.starts_with('b') || name == "sc" || name == "rfi";
}

constexpr std::string_view kReleaseFence = "\tstd::atomic_thread_fence(std::memory_order_release);\n";
constexpr std::string_view kAcquireFence = "\tstd::atomic_thread_fence(std::memory_order_acquire);\n";

}  // namespace

namespace rex::codegen {

const char* AuthorityName(FunctionAuthority auth) {
  switch (auth) {
    case FunctionAuthority::kGapFill:
      return "gap_fill";
    case FunctionAuthority::kDiscovered:
      return "discovered";
    case FunctionAuthority::kVTable:
      return "vtable";
    case FunctionAuthority::kHelper:
      return "helper";
    case FunctionAuthority::kPData:
      return "pdata";
    case FunctionAuthority::kConfig:
      return "config";
    case FunctionAuthority::kImport:
      return "import";
    default:
      return "unknown";
  }
}

FunctionNode::FunctionNode(u32 base, u32 size, FunctionAuthority authority)
    : base_(base), size_(size), authority_(authority), state_(FunctionState::kRegistered) {
  char buf[32];
  snprintf(buf, sizeof(buf), "sub_%08X", base);
  name_ = buf;
}

void FunctionNode::Discover(std::vector<Block> blocks,
                            std::vector<rex::codegen::detail::Instruction*> instructions,
                            std::set<u32> labels) {
  assert(CanDiscover() && "Invalid state transition: must be kRegistered");

  if (!IsImport()) {
    assert(!blocks.empty() && "Non-import function must have blocks");
  }

  blocks_ = std::move(blocks);
  instructions_ = std::move(instructions);
  labels_ = std::move(labels);

  for (const auto& block : blocks_) {
    u32 block_end = block.base + block.size;
    if (block_end > base_ + size_) {
      size_ = block_end - base_;
    }
  }

  state_ = FunctionState::kDiscovered;
  REXCG_DEBUG("FunctionNode 0x{:08X} ({}): DISCOVERED with {} blocks, {} instructions, {} labels",
              base_, name_, blocks_.size(), instructions_.size(), labels_.size());
}

void FunctionNode::DiscoverAsImport() {
  assert(CanDiscover() && "Invalid state transition: must be kRegistered");
  assert(IsImport() && "Only imports can use DiscoverAsImport()");

  state_ = FunctionState::kDiscovered;
  REXCG_DEBUG("FunctionNode 0x{:08X} ({}): DISCOVERED as import", base_, name_);
}

bool FunctionNode::CanSeal() const {
  if (state_ != FunctionState::kDiscovered)
    return false;
  if (IsImport())
    return true;
  if (blocks_.empty())
    return false;
  if (!unresolved_jumps_.empty())
    return false;
  return true;
}

void FunctionNode::AddBlock(Block block) {
  blocks_.push_back(block);

  u32 block_end = block.base + block.size;
  if (block_end > base_ + size_) {
    size_ = block_end - base_;
  }
}

bool FunctionNode::ContainsAddress(u32 addr) const {
  if (addr < base_ || addr >= base_ + size_) {
    return false;
  }

  if (blocks_.empty()) {
    return true;
  }

  for (const auto& block : blocks_) {
    if (block.Contains(addr)) {
      return true;
    }
  }

  // CONFIG and PDATA trust the declared size, as out of line switch cases sit after the epilogue.
  if (authority_ == FunctionAuthority::kConfig || authority_ == FunctionAuthority::kPData) {
    return true;
  }

  return false;
}

void FunctionNode::AddLabel(u32 addr) {
  labels_.insert(addr);
}

void FunctionNode::AddCall(u32 site, CallTarget target) {
  calls_.push_back({site, std::move(target)});
}

void FunctionNode::AddTailCall(u32 site, CallTarget target) {
  tail_calls_.push_back({site, std::move(target)});
}

void FunctionNode::AddJumpTable(JumpTable jt) {
  for (u32 target : jt.targets) {
    labels_.insert(target);
  }
  jump_tables_.push_back(std::move(jt));
}

void FunctionNode::AddUnresolvedJump(u32 site, u32 target, bool is_call, bool conditional) {
  unresolved_jumps_.push_back({site, target, is_call, conditional});
}

void FunctionNode::RemoveUnresolvedJump(u32 site) {
  auto it = std::remove_if(unresolved_jumps_.begin(), unresolved_jumps_.end(),
                           [site](const UnresolvedJump& j) { return j.site == site; });
  unresolved_jumps_.erase(it, unresolved_jumps_.end());
}

bool FunctionNode::TryResolveAgainst(FunctionNode* new_function) {
  if (IsSealed())
    return false;
  if (!new_function)
    return false;

  bool any_resolved = false;

  for (auto it = unresolved_jumps_.begin(); it != unresolved_jumps_.end();) {
    if (it->target == new_function->GetBase()) {
      REXCG_TRACE("FunctionNode 0x{:08X}: resolved jump 0x{:08X} -> 0x{:08X} as external to {}",
                  base_, it->site, it->target, new_function->GetName());

      AddTailCall(it->site, CallTarget::MakeFunction(new_function));

      it = unresolved_jumps_.erase(it);
      any_resolved = true;
    } else {
      ++it;
    }
  }

  return any_resolved;
}

bool FunctionNode::TryResolveAgainstImport(u32 import_addr, const std::string& import_name) {
  if (IsSealed())
    return false;

  bool any_resolved = false;

  for (auto it = unresolved_jumps_.begin(); it != unresolved_jumps_.end();) {
    if (it->target == import_addr) {
      REXCG_TRACE("FunctionNode 0x{:08X}: resolved jump 0x{:08X} -> 0x{:08X} as import {}", base_,
                  it->site, it->target, import_name);

      AddTailCall(it->site, CallTarget::MakeImport(import_addr, import_name));

      it = unresolved_jumps_.erase(it);
      any_resolved = true;
    } else {
      ++it;
    }
  }

  return any_resolved;
}

bool FunctionNode::TryResolveAsInternalLabel(u32 target) {
  if (!ContainsAddress(target)) {
    return false;
  }

  AddLabel(target);
  return true;
}

void FunctionNode::AbsorbRegion(u32 region_base, u32 region_size) {
  assert(state_ != FunctionState::kSealed && "Cannot absorb into SEALED function");

  AddBlock({region_base, region_size});

  REXCG_DEBUG("FunctionNode 0x{:08X}: absorbed region 0x{:08X}-0x{:08X}, new size=0x{:X}", base_,
              region_base, region_base + region_size, size_);
}

void FunctionNode::Seal() {
  assert(CanSeal() && "Cannot seal: invariants not met");

  std::sort(blocks_.begin(), blocks_.end(),
            [](const Block& a, const Block& b) { return a.base < b.base; });

  if (blocks_.size() > 1) {
    std::vector<Block> merged;
    merged.reserve(blocks_.size());
    merged.push_back(blocks_[0]);

    for (size_t i = 1; i < blocks_.size(); i++) {
      Block& last = merged.back();
      const Block& curr = blocks_[i];

      if (curr.base <= last.GetEnd()) {
        u32 new_end = std::max(last.GetEnd(), curr.GetEnd());
        last.size = new_end - last.base;
        REXCG_TRACE(
            "FunctionNode 0x{:08X}: merged overlapping blocks 0x{:08X}-0x{:08X} and "
            "0x{:08X}-0x{:08X}",
            base_, last.base, last.base + last.size - (new_end - last.GetEnd()), curr.base,
            curr.GetEnd());
      } else {
        merged.push_back(curr);
      }
    }

    if (merged.size() < blocks_.size()) {
      REXCG_DEBUG("FunctionNode 0x{:08X}: reduced {} blocks to {} after merging", base_,
                  blocks_.size(), merged.size());
      blocks_ = std::move(merged);
    }
  }

  state_ = FunctionState::kSealed;

  REXCG_TRACE(
      "FunctionNode 0x{:08X} ({}): SEALED with {} blocks, {} labels, {} calls, {} tail calls",
      base_, name_, blocks_.size(), labels_.size(), calls_.size(), tail_calls_.size());
}

namespace {

template <class... Args>
void EmitPrintln(std::string& out, std::format_string<Args...> fmt, Args&&... args) {
  std::vformat_to(std::back_inserter(out), fmt.get(), std::make_format_args(args...));
  out += '\n';
}

template <class... Args>
void EmitPrint(std::string& out, std::format_string<Args...> fmt, Args&&... args) {
  std::vformat_to(std::back_inserter(out), fmt.get(), std::make_format_args(args...));
}

/** Builds one assignment per localized nonvolatile, from the locals into ctx or back. */
std::string RegisterSyncLines(const RecompilerLocalVariables& locals, bool to_ctx) {
  std::string lines;
  auto copy = [&](const std::string& name) {
    if (to_ctx)
      EmitPrintln(lines, "\tctx.{0} = {0};", name);
    else
      EmitPrintln(lines, "\t{0} = ctx.{0};", name);
  };
  for (size_t i = 14; i < 32; ++i) {
    if (locals.r[i])
      copy(std::format("r{}", i));
  }
  for (size_t i = 14; i < 32; ++i) {
    if (locals.f[i])
      copy(std::format("f{}", i));
  }
  for (size_t i = 14; i < 128; ++i) {
    if ((i < 32 || i >= 64) && locals.v[i])
      copy(std::format("v{}", i));
  }
  for (size_t i = 2; i < 6; ++i) {
    if (locals.cr[i])
      copy(std::format("cr{}", i));
  }
  return lines;
}

/** Replaces each sync placeholder line with the copies, known only once the body is emitted. */
void ExpandRegisterSync(std::string& body, const RecompilerLocalVariables& locals) {
  for (const bool to_ctx : {true, false}) {
    const std::string marker = std::format("\t{}\n", to_ctx ? kSyncToCtx : kSyncFromCtx);
    const std::string lines = RegisterSyncLines(locals, to_ctx);
    for (size_t at = body.find(marker); at != std::string::npos;
         at = body.find(marker, at + lines.size())) {
      body.replace(at, marker.size(), lines);
    }
  }
}

MMIOClassification ClassifyFunctionMMIO(const FunctionNode& node, const EmitContext& ctx) {
  std::vector<MMIOCodeBlock> blocks;
  std::vector<JumpTable> jump_tables(node.GetJumpTables().begin(), node.GetJumpTables().end());
  std::vector<u32> hook_sites;
  std::vector<u32> hook_targets;
  for (const auto& block : node.GetBlocks()) {
    const u8* bytes = ctx.binary.Translate(block.base);
    if (!bytes) {
      continue;
    }
    blocks.push_back({block.base, std::span<const u8>(bytes, block.size)});
    for (u32 address = block.base; address < block.GetEnd(); address += 4) {
      if (const auto table = ctx.config.switch_tables.find(address);
          table != ctx.config.switch_tables.end()) {
        jump_tables.push_back(table->second);
        jump_tables.back().bctr_address = address;
      }
      if (const auto hook = ctx.config.mid_asm_hooks.find(address);
          hook != ctx.config.mid_asm_hooks.end()) {
        hook_sites.push_back(address);
        for (u32 target : {hook->second.jump_address, hook->second.jump_address_on_true,
                           hook->second.jump_address_on_false}) {
          if (target != 0) {
            hook_targets.push_back(target);
          }
        }
      }
    }
  }
  return ClassifyMMIO(
      {blocks, jump_tables, hook_sites, hook_targets, &ctx.config.declared_mmio_accesses});
}

}  // namespace

namespace {

/** Reports whether control can continue past an instruction to the next address. */
bool FallsThrough(const FunctionGraph& graph, const rex::codegen::detail::Instruction& insn) {
  using rex::codegen::detail::Opcode;
  switch (insn.opcode) {
    case Opcode::b:
    case Opcode::ba:
    case Opcode::bc:
    case Opcode::bca:
    case Opcode::bclr:
    case Opcode::bcctr:
      return !insn.IsBranchAlways();
    case Opcode::bl:
    case Opcode::bla:
      return !(insn.branch_target && graph.IsNoReturn(*insn.branch_target));
    default:
      return !insn.IsTrapAlways();
  }
}

struct SpinInsn {
  u32 addr = 0;
  u32 word = 0;
  bool is_barrier = false;
  bool is_load = false;
  bool is_store = false;
  bool is_const_def = false;
  bool is_xform_load = false;
  bool is_reserve_load = false;
  bool is_pure_ctr_branch = false;
  bool writes_ctr = false;
  bool falls_through = true;
  u8 load_ra = 0;
  u8 load_rb = 0;
  u8 self_update_reg = 0;
  std::optional<u32> branch_target;
};

/**
 * Finds loop header labels that need a zero-instruction compiler barrier (`REX_SPIN_BARRIER`)
 * under non-volatile guest memory so LLVM can never hoist a shared-memory spin-wait load out of
 * a call-free, barrier-free loop or sink a preceding store past it.
 *
 * Also identifies exit points of provably pure cross-thread spin-wait loops (store-free,
 * barrier-free cycles whose loads all address loop-invariant or constant-materialized non-stack
 * memory) so `load_order_acquire_fences` can emit a single acquire fence on loop exit.
 *
 * A back-edge `B -> H` is skipped only when one of the following holds soundly:
 *  1. Every path from `H` to `B` crosses a host/guest call, midasm hook, barrier, or atomic CAS.
 *  2. The barrier-free cycle `S` contains zero guest memory loads (e.g. `memset` / `dcbz`).
 *  3. `B` is a pure single-exit `bdnz`/`bdz` loop (ignores CR, no `mtctr` in `S`, no other exit).
 *  4. Every guest load in `S` (excluding `lwarx`/`ldarx`) addresses a strictly self-updating
 *     induction GPR (`addi r,r,nonzero` or D/DS update load with nonzero displacement) with no
 *     other writes to that GPR in `S` (e.g. `memcpy`, `strlen`, streaming loops).
 */
void ComputeSpinBarrierLabels(const FunctionNode& node, const EmitContext& ctx,
                              std::unordered_set<u32>& out_barriers,
                              std::unordered_set<u32>& out_spin_exit_after_branch,
                              std::unordered_set<u32>& out_spin_exit_labels) {
  out_barriers.clear();
  out_spin_exit_after_branch.clear();
  out_spin_exit_labels.clear();

  std::vector<SpinInsn> insns;
  size_t total_words = 0;
  for (const auto& block : node.GetBlocks()) {
    total_words += block.size / 4;
  }
  insns.reserve(total_words);

  const bool elides_or_inlines_millicode =
      ctx.config.inline_millicode || ctx.config.non_volatile_registers_as_local_variables;

  for (const auto& block : node.GetBlocks()) {
    const u8* block_bytes = ctx.binary.Translate(block.base);
    if (!block_bytes)
      continue;
    for (u32 addr = block.base; addr < block.GetEnd(); addr += 4) {
      const u32 word = memory::load<be_u32>(block_bytes + (addr - block.base));
      SpinInsn si;
      si.addr = addr;
      si.word = word;

      const u32 op = word >> 26;
      const u32 xo = (word >> 1) & 0x3FFu;

      if (ctx.config.mid_asm_hooks.contains(addr)) {
        si.is_barrier = true;
      }

      if (op == 17) {  // sc
        si.is_barrier = true;
      } else if (op == 18) {  // b / ba / bl / bla
        const i32 offset = rex::codegen::detail::Instruction::GetIOffset(word);
        const u32 target = (word & 2) ? static_cast<u32>(offset) : addr + static_cast<u32>(offset);
        if (word & 1) {  // bl / bla
          if (target != addr + 4) {
            const auto* callee = ctx.graph.GetFunction(target);
            const bool local_millicode =
                callee && callee->GetMillicode() && elides_or_inlines_millicode;
            if (!local_millicode) {
              si.is_barrier = true;
            }
          }
        } else {  // b / ba
          si.branch_target = target;
          si.falls_through = false;
        }
      } else if (op == 16) {  // bc / bca / bcl / bcla
        const u32 bo = (word >> 21) & 31u;
        const i32 offset = rex::codegen::detail::Instruction::GetBOffset(word);
        const u32 target = (word & 2) ? static_cast<u32>(offset) : addr + static_cast<u32>(offset);
        if (word & 1) {
          si.is_barrier = true;
        } else {
          si.branch_target = target;
          const bool always = (bo & 0x14u) == 0x14u;
          si.falls_through = !always;
          si.is_pure_ctr_branch = ((bo & 0x14u) == 0x10u);
        }
      } else if (op == 19) {  // bclr / bcctr
        const u32 bo = (word >> 21) & 31u;
        if (xo == 16 || xo == 528) {
          if (word & 1) {
            si.is_barrier = true;
          } else if ((bo & 0x14u) == 0x14u) {
            si.falls_through = false;
          }
        }
      } else if (op == 31) {
        if (xo == 598 || xo == 854 || xo == 150 || xo == 214) {
          // sync / lwsync / eieio / stwcx. / stdcx.
          si.is_barrier = true;
        } else if (xo == 467) {  // mtspr
          const u32 spr_raw = (word >> 11) & 0x3FFu;
          const u32 spr = ((spr_raw & 31u) << 5) | (spr_raw >> 5);
          if (spr == 9) {
            si.writes_ctr = true;
          }
        } else {
          switch (xo) {
            case 20:  // lwarx
            case 84:  // ldarx
              si.is_load = true;
              si.is_xform_load = true;
              si.is_reserve_load = true;
              si.load_ra = static_cast<u8>((word >> 16) & 31u);
              si.load_rb = static_cast<u8>((word >> 11) & 31u);
              break;
            case 7:
            case 21:
            case 23:
            case 39:
            case 53:
            case 55:
            case 71:
            case 87:
            case 103:
            case 119:
            case 279:
            case 311:
            case 341:
            case 343:
            case 359:
            case 373:
            case 375:
            case 519:
            case 533:
            case 534:
            case 535:
            case 551:
            case 567:
            case 597:
            case 599:
            case 631:
            case 775:
            case 790:
            case 807:
              si.is_load = true;
              si.is_xform_load = true;
              si.load_ra = static_cast<u8>((word >> 16) & 31u);
              si.load_rb = static_cast<u8>((word >> 11) & 31u);
              break;
            case 135:  // stvebx
            case 149:  // stdx
            case 151:  // stwx
            case 167:  // stvehx
            case 181:  // stdux
            case 183:  // stwux
            case 199:  // stvewx
            case 215:  // stbx
            case 231:  // stvx
            case 247:  // stbux
            case 407:  // sthx
            case 439:  // sthux
            case 487:  // stvxl
            case 661:  // stswx
            case 662:  // stwbrx
            case 663:  // stfsx
            case 695:  // stfsux
            case 725:  // stswi
            case 727:  // stfdx
            case 759:  // stfdux
            case 918:  // sthbrx
            case 983:  // stfiwx
            case 1014: // dcbz
              si.is_store = true;
              break;
            default:
              break;
          }
        }
      } else if (op == 14) {  // addi / li
        const u32 rt = (word >> 21) & 31u;
        const u32 ra = (word >> 16) & 31u;
        const i16 simm = static_cast<i16>(word & 0xFFFFu);
        if (ra == 0) {
          si.is_const_def = true;
        } else if (rt != 0 && rt == ra && simm != 0) {
          si.self_update_reg = static_cast<u8>(rt);
        }
      } else if (op == 15) {  // addis / lis
        const u32 ra = (word >> 16) & 31u;
        if (ra == 0) {
          si.is_const_def = true;
        }
      } else if (op == 36 || op == 37 || op == 38 || op == 39 || op == 44 || op == 45 ||
                 op == 47 || op == 52 || op == 53 || op == 54 || op == 55 || op == 62) {
        si.is_store = true;
      } else if (op == 32 || op == 33 || op == 34 || op == 35 || op == 40 || op == 41 ||
                 op == 42 || op == 43 || op == 46 || op == 48 || op == 49 || op == 50 ||
                 op == 51) {
        si.is_load = true;
        si.load_ra = static_cast<u8>((word >> 16) & 31u);
        const bool is_update =
            (op == 33 || op == 35 || op == 41 || op == 43 || op == 49 || op == 51);
        const i16 simm = static_cast<i16>(word & 0xFFFFu);
        if (is_update && si.load_ra != 0 && simm != 0) {
          si.self_update_reg = si.load_ra;
        }
      } else if (op == 58) {  // ld / ldu / lwa
        si.is_load = true;
        si.load_ra = static_cast<u8>((word >> 16) & 31u);
        const bool is_update = (word & 3u) == 1u;
        const i16 ds = static_cast<i16>(word & 0xFFFCu);
        if (is_update && si.load_ra != 0 && ds != 0) {
          si.self_update_reg = si.load_ra;
        }
      } else if (op == 4) {  // VMX128
        const int id = rex::codegen::detail::LookupID(word);
        switch (id) {
          case PPC_INST_LVX128:
          case PPC_INST_LVXL128:
          case PPC_INST_LVLX128:
          case PPC_INST_LVRX128:
          case PPC_INST_LVEWX128:
            si.is_load = true;
            si.is_xform_load = true;
            si.load_ra = static_cast<u8>((word >> 16) & 31u);
            si.load_rb = static_cast<u8>((word >> 11) & 31u);
            break;
          case PPC_INST_STVX128:
          case PPC_INST_STVXL128:
          case PPC_INST_STVLX128:
          case PPC_INST_STVRX128:
          case PPC_INST_STVEWX128:
            si.is_store = true;
            break;
          default:
            break;
        }
      }

      insns.push_back(si);
    }
  }

  if (insns.empty())
    return;

  std::ranges::sort(insns, {}, &SpinInsn::addr);
  const size_t n = insns.size();
  auto find_idx = [&](u32 addr) -> std::optional<size_t> {
    const auto it = std::ranges::lower_bound(insns, addr, {}, &SpinInsn::addr);
    if (it != insns.end() && it->addr == addr) {
      return static_cast<size_t>(it - insns.begin());
    }
    return std::nullopt;
  };

  std::vector<std::vector<size_t>> succ(n);
  std::vector<std::vector<size_t>> pred(n);
  std::vector<u8> has_external_edge(n, 0);
  std::vector<std::pair<size_t, size_t>> back_edges;

  auto add_edge = [&](size_t from, size_t to) {
    succ[from].push_back(to);
    pred[to].push_back(from);
  };

  for (size_t i = 0; i < n; ++i) {
    const SpinInsn& si = insns[i];
    if (si.falls_through) {
      if (i + 1 < n && insns[i + 1].addr == si.addr + 4) {
        if (!si.is_barrier) {
          add_edge(i, i + 1);
        }
      } else {
        has_external_edge[i] = 1;
      }
    }
    if (si.branch_target) {
      if (const auto to = find_idx(*si.branch_target)) {
        if (*to <= i) {
          back_edges.emplace_back(i, *to);
        }
        if (!si.is_barrier) {
          add_edge(i, *to);
        }
      } else {
        has_external_edge[i] = 1;
      }
    }
    const JumpTable* jt = nullptr;
    if (const auto it = ctx.config.switch_tables.find(si.addr);
        it != ctx.config.switch_tables.end()) {
      jt = &it->second;
    } else {
      for (const auto& auto_jt : node.GetJumpTables()) {
        if (auto_jt.bctr_address == si.addr) {
          jt = &auto_jt;
          break;
        }
      }
    }
    if (jt) {
      for (u32 target : jt->targets) {
        if (const auto to = find_idx(target)) {
          if (*to <= i) {
            back_edges.emplace_back(i, *to);
          }
          if (!si.is_barrier) {
            add_edge(i, *to);
          }
        } else {
          has_external_edge[i] = 1;
        }
      }
    } else if (!si.falls_through && !si.branch_target) {
      has_external_edge[i] = 1;
    }
  }

  if (back_edges.empty())
    return;

  std::vector<u8> fwd_seen(n, 0);
  std::vector<u8> bwd_seen(n, 0);
  std::vector<size_t> queue;
  queue.reserve(64);
  std::vector<size_t> cycle_nodes;
  cycle_nodes.reserve(64);

  for (const auto& [b_idx, h_idx] : back_edges) {
    const u32 h_addr = insns[h_idx].addr;
    if (out_barriers.contains(h_addr))
      continue;
    if (insns[h_idx].is_barrier || insns[b_idx].is_barrier)
      continue;

    std::fill(fwd_seen.begin(), fwd_seen.end(), 0);
    queue.clear();
    fwd_seen[h_idx] = 1;
    queue.push_back(h_idx);
    for (size_t head = 0; head < queue.size(); ++head) {
      const size_t u = queue[head];
      if (u == b_idx)
        continue;
      for (size_t v : succ[u]) {
        if (!fwd_seen[v] && !insns[v].is_barrier) {
          fwd_seen[v] = 1;
          queue.push_back(v);
        }
      }
    }
    if (!fwd_seen[b_idx])
      continue;

    std::fill(bwd_seen.begin(), bwd_seen.end(), 0);
    queue.clear();
    bwd_seen[b_idx] = 1;
    queue.push_back(b_idx);
    for (size_t head = 0; head < queue.size(); ++head) {
      const size_t u = queue[head];
      if (u == h_idx)
        continue;
      for (size_t v : pred[u]) {
        if (fwd_seen[v] && !bwd_seen[v]) {
          bwd_seen[v] = 1;
          queue.push_back(v);
        }
      }
    }

    cycle_nodes.clear();
    bool has_load = false;
    bool writes_ctr = false;
    bool has_other_exit = false;
    for (size_t u : queue) {
      cycle_nodes.push_back(u);
      const SpinInsn& si = insns[u];
      if (si.is_load)
        has_load = true;
      if (si.writes_ctr)
        writes_ctr = true;
      if (u != b_idx) {
        if (has_external_edge[u]) {
          has_other_exit = true;
        } else {
          for (size_t v : succ[u]) {
            if (!bwd_seen[v]) {
              has_other_exit = true;
              break;
            }
          }
        }
      }
    }

    if (!has_load)
      continue;

    if (insns[b_idx].is_pure_ctr_branch && !writes_ctr && !has_other_exit)
      continue;

    std::array<u32, 32> self_updates{};
    u32 other_writes = 0;
    for (size_t u : cycle_nodes) {
      const SpinInsn& si = insns[u];
      u32 defs = rex::codegen::detail::GetRegisterEffects(
                     rex::codegen::detail::DecodeInstruction(si.addr, si.word))
                     .gpr_def;
      if (si.self_update_reg != 0) {
        ++self_updates[si.self_update_reg];
        defs &= ~(1u << si.self_update_reg);
      }
      other_writes |= defs;
    }

    u32 strictly_varying = 0;
    for (u32 r = 1; r < 32; ++r) {
      if (self_updates[r] > 0 && ((other_writes >> r) & 1u) == 0) {
        strictly_varying |= (1u << r);
      }
    }

    bool all_loads_varying = true;
    for (size_t u : cycle_nodes) {
      const SpinInsn& si = insns[u];
      if (!si.is_load)
        continue;
      if (si.is_reserve_load) {
        all_loads_varying = false;
        break;
      }
      const bool ra_varies = si.load_ra != 0 && ((strictly_varying >> si.load_ra) & 1u) != 0;
      const bool rb_varies = si.is_xform_load && ((strictly_varying >> si.load_rb) & 1u) != 0;
      if (!ra_varies && !rb_varies) {
        all_loads_varying = false;
        break;
      }
    }

    if (!all_loads_varying) {
      out_barriers.insert(h_addr);

      // Pure spin-wait loop detection for consumer acquire fences: store-free, barrier-free cycle
      // where every load reads a loop-invariant (or constant-materialized) address and at least
      // one load is non-stack. Such a loop can only terminate when another thread writes that word.
      bool has_store = false;
      bool has_non_stack_load = false;
      u32 non_const_defs = 0;
      for (size_t u : cycle_nodes) {
        const SpinInsn& si = insns[u];
        if (si.is_store) {
          has_store = true;
          break;
        }
        if (!si.is_const_def) {
          non_const_defs |= rex::codegen::detail::GetRegisterEffects(
                                rex::codegen::detail::DecodeInstruction(si.addr, si.word))
                                .gpr_def;
        }
      }
      if (!has_store) {
        bool all_loads_invariant = true;
        for (size_t u : cycle_nodes) {
          const SpinInsn& si = insns[u];
          if (!si.is_load)
            continue;
          if (si.load_ra != 1) {
            has_non_stack_load = true;
          }
          const bool ra_written = si.load_ra != 0 && ((non_const_defs >> si.load_ra) & 1u) != 0;
          const bool rb_written =
              si.is_xform_load && si.load_rb != 0 && ((non_const_defs >> si.load_rb) & 1u) != 0;
          if (ra_written || rb_written) {
            all_loads_invariant = false;
            break;
          }
        }
        if (has_non_stack_load && all_loads_invariant) {
          for (size_t u : cycle_nodes) {
            const SpinInsn& si = insns[u];
            if (si.falls_through && u + 1 < n && insns[u + 1].addr == si.addr + 4 &&
                !bwd_seen[u + 1]) {
              out_spin_exit_after_branch.insert(si.addr);
            }
            if (si.branch_target) {
              if (const auto to = find_idx(*si.branch_target); to && !bwd_seen[*to]) {
                out_spin_exit_labels.insert(insns[*to].addr);
              }
            }
          }
        }
      }
    }
  }
}

}  // namespace

std::string FunctionNode::EmitCpp(const EmitContext& ctx) const {
  if (GetAuthority() == FunctionAuthority::kImport) {
    return "";
  }

  std::string out;

  if (GetBlocks().empty()) {
    REXCG_WARN("Function 0x{:08X} has no blocks, generating stub", GetBase());

    std::string name;
    if (GetBase() == ctx.entry_point) {
      name = "xstart";
    } else if (!name_.empty()) {
      name = name_;
    } else {
      name = std::format("sub_{:08X}", GetBase());
    }

    EmitPrintln(out, "// STUB: Function at 0x{:08X} has no discovered code blocks", GetBase());
    EmitPrintln(out, "DEFINE_REX_FUNC({}) {{", name);
    EmitPrintln(out, "\tREX_FUNC_PROLOGUE();");
    EmitPrintln(out, "}}\n");
    return out;
  }

  const auto& info = GetExceptionInfo();
  const SEHExceptionInfo* seh_info = info ? info->AsSEH() : nullptr;
  if (seh_info && !seh_info->scopes.empty()) {
    REXCG_TRACE("Function 0x{:08X} has {} SEH scopes", GetBase(), seh_info->scopes.size());
  }

  struct EmitScratch {
    std::unordered_set<size_t> labels;
    std::unordered_set<u32> unknown_labels;
    std::unordered_set<u32> spin_barrier_labels;
    std::unordered_set<u32> spin_exit_after_branch;
    std::unordered_set<u32> spin_exit_labels;
    std::string body;
    std::unordered_set<size_t> emitted_labels;
    std::unordered_map<u32, CSRState> pending_entries;
    std::unordered_map<u32, CSRState> label_entries;

    EmitScratch() {
      labels.reserve(64);
      body.reserve(8192);
    }
  };
  thread_local EmitScratch scratch;
  auto& labels = scratch.labels;
  auto& unknown_labels = scratch.unknown_labels;
  auto& spin_barrier_labels = scratch.spin_barrier_labels;
  auto& spin_exit_after_branch = scratch.spin_exit_after_branch;
  auto& spin_exit_labels = scratch.spin_exit_labels;
  labels.clear();
  unknown_labels.clear();
  spin_barrier_labels.clear();
  spin_exit_after_branch.clear();
  spin_exit_labels.clear();
  bool has_backward_branch = false;

  for (const auto& block : GetBlocks()) {
    auto* block_data = reinterpret_cast<const u32*>(ctx.binary.Translate(block.base));
    if (!block_data)
      continue;

    for (size_t addr = block.base; addr < block.GetEnd(); addr += 4) {
      const u32 instruction =
          memory::load<be_u32>(reinterpret_cast<const u8*>(block_data) + addr - block.base);
      if (!PPC_BL(instruction)) {
        const size_t op = PPC_OP(instruction);
        if (op == PPC_OP_B || op == PPC_OP_BC) {
          const size_t target = addr + (op == PPC_OP_B ? PPC_BI(instruction) : PPC_BD(instruction));
          labels.emplace(target);
          if (target <= addr) {
            has_backward_branch = true;
            if (!ctx.config.fpcr_sticky_ftz) {
              unknown_labels.insert(static_cast<u32>(target));
            }
          }
        }
      }

      auto st_it = ctx.config.switch_tables.find(static_cast<u32>(addr));
      if (st_it != ctx.config.switch_tables.end()) {
        for (auto label : st_it->second.targets) {
          labels.emplace(label);
          unknown_labels.insert(label);
          if (label <= addr) {
            has_backward_branch = true;
          }
        }
      }

      // Game patch files built in (config.code_patch_words): branch labels of the new instructions, and one
      // switch per patch, defined once per output file and registered with the Guide's patch list.
      if (auto cp = ctx.config.code_patch_words.find(static_cast<u32>(addr));
          cp != ctx.config.code_patch_words.end()) {
        for (const auto& [index, word] : cp->second) {
          if (!PPC_BL(word)) {
            if (PPC_OP(word) == PPC_OP_B && !(word & 2)) {
              labels.emplace(addr + PPC_BI(word));
              unknown_labels.insert(static_cast<u32>(addr + PPC_BI(word)));
            } else if (PPC_OP(word) == PPC_OP_BC && !(word & 2)) {
              labels.emplace(addr + PPC_BD(word));
              unknown_labels.insert(static_cast<u32>(addr + PPC_BD(word)));
            }
          }
          const auto& patch = ctx.config.code_patches[index];
          std::string name;
          for (char c : patch.name) {
            if (c == '"' || c == '\\') name += '\\';
            name += (c == '\n' || c == '\r') ? ' ' : c;
          }
          EmitPrintln(out,
                      "#ifndef REX_CODE_PATCH_{0}\n#define REX_CODE_PATCH_{0}\n#include <rex/kernel/game_patches.h>\n"
                      "inline std::atomic<bool> rex_code_patch_{0}{{false}};\n"
                      "[[maybe_unused]] static const bool rex_code_patch_{0}_registered = "
                      "(rex::patches::RegisterBuiltIn(0x{1:08X}, 0x{2:016X}ull, \"{3}\", &rex_code_patch_{0}), true);\n#endif",
                      index, patch.title_id, patch.module_hash, name);
        }
      }

      auto hook_it = ctx.config.mid_asm_hooks.find(static_cast<u32>(addr));
      if (hook_it != ctx.config.mid_asm_hooks.end()) {
        const bool returns_bool =
            hook_it->second.return_on_false || hook_it->second.return_on_true ||
            hook_it->second.jump_address_on_false != 0 || hook_it->second.jump_address_on_true != 0;
        if (hook_it->second.from_source) {
          EmitPrint(out, "extern \"C\" {} {}(", returns_bool ? "bool" : "void",
                    hook_it->second.name);
          for (size_t index = 0; index < hook_it->second.parameters.size(); ++index) {
            EmitPrint(out, "{}{}", index == 0 ? "" : ", ", hook_it->second.parameters[index]);
          }
          EmitPrintln(out, ");\n");
        } else {
          if (returns_bool) {
            EmitPrint(out, "extern bool ");
          } else {
            EmitPrint(out, "extern void ");
          }

          EmitPrint(out, "{}(", hook_it->second.name);
          for (auto& reg : hook_it->second.registers) {
            if (out.back() != '(')
              out += ", ";

            switch (reg[0]) {
              case 'c':
                if (reg == "ctx")
                  EmitPrint(out, "PPCContext& ctx");
                else if (reg == "ctr")
                  EmitPrint(out, "PPCRegister& ctr");
                else
                  EmitPrint(out, "PPCCRRegister& {}", reg);
                break;
              case 'x':
                EmitPrint(out, "PPCXERRegister& xer");
                break;
              case 'r':
                EmitPrint(out, "PPCRegister& {}", reg);
                break;
              case 'f':
                if (reg == "fpscr")
                  EmitPrint(out, "PPCFPSCRRegister& fpscr");
                else
                  EmitPrint(out, "PPCRegister& {}", reg);
                break;
              case 'v':
                EmitPrint(out, "PPCVRegister& {}", reg);
                break;
              default:
                break;
            }
          }

          EmitPrintln(out, ");\n");
        }

        for (const u32 jump : {hook_it->second.jump_address, hook_it->second.jump_address_on_true,
                               hook_it->second.jump_address_on_false}) {
          if (jump != 0) {
            labels.emplace(jump);
            unknown_labels.insert(jump);
          }
        }
      }
    }
  }

  for (const auto& jt : GetJumpTables()) {
    for (auto label : jt.targets) {
      labels.emplace(label);
      unknown_labels.insert(label);
      if (label <= jt.bctr_address) {
        has_backward_branch = true;
      }
    }
  }

  if ((ctx.config.non_volatile_memory || ctx.config.load_order_acquire_fences) &&
      has_backward_branch) {
    ComputeSpinBarrierLabels(*this, ctx, spin_barrier_labels, spin_exit_after_branch,
                             spin_exit_labels);
  }

  const MMIOClassification mmio = ClassifyFunctionMMIO(*this, ctx);
  for (const MMIOSite& site : mmio.sites) {
    if (site.reason == MMIOReason::kUnsupported) {
      REXCG_ERROR(
          "0x{:08X} reaches the register block at 0x{:08X} through an instruction "
          "codegen cannot route, it stays a plain access",
          site.address, site.target);
    }
    if (ctx.mmio_sites) {
      ctx.mmio_sites->push_back({GetBase(), site});
    }
  }

  std::string name;
  if (GetBase() == ctx.entry_point) {
    name = "xstart";
  } else if (!name_.empty()) {
    name = name_;
  } else {
    name = std::format("sub_{:08X}", GetBase());
  }

  EmitPrintln(out, "DEFINE_REX_FUNC({}) {{", name);
  EmitPrintln(out, "\tREX_FUNC_PROLOGUE();");

  const bool generate_seh =
      seh_info && !seh_info->scopes.empty() && ctx.config.generate_exception_handlers;

  const JumpTable* active_jt = nullptr;
  CSRState csr_state = CSRState::kUnknown;
  RecompilerLocalVariables local_variables;

  auto& body = scratch.body;
  body.clear();

  ppc_insn insn;
  auto& emitted_labels = scratch.emitted_labels;
  StackForwarding forwarding;
  auto& pending_entries = scratch.pending_entries;
  auto& label_entries = scratch.label_entries;
  bool restart = false;

  do {
    restart = false;
    body.clear();
    local_variables = RecompilerLocalVariables{};
    emitted_labels.clear();
    pending_entries.clear();
    label_entries.clear();
    csr_state = CSRState::kUnknown;
    bool prev_falls_through = false;
    u32 prev_end = 0;
    // config.store_order_fences: the barrier seen in this straight run, the shared stores after
    // it, and where the last shared store before any barrier starts in body.
    bool order_barrier = false;
    int order_stores = 0;
    size_t order_last = std::string::npos;
    const auto order_reset = [&] {
      order_barrier = false;
      order_stores = 0;
      order_last = std::string::npos;
    };
    // Both rules may pick the same store; it gets one fence.
    const auto insert_fence = [&](size_t at) {
      if (body.compare(at, kReleaseFence.size(), kReleaseFence) != 0) {
        body.insert(at, kReleaseFence);
      }
    };
    const auto order_step = [&](const ppc_insn& in, size_t at) {
      const int in_id = ResolveID(in);
      if (in_id == PPC_INST_SYNC || in_id == PPC_INST_LWSYNC || in_id == PPC_INST_EIEIO) {
        if (!order_barrier && order_last != std::string::npos) {
          insert_fence(order_last);
        }
        order_reset();
        order_barrier = true;
      } else if (EndsStraightRun(in)) {
        order_reset();
      } else if (IsSharedStore(in)) {
        if (!order_barrier) {
          order_last = at;
        } else if (order_stores++ > 0) {
          insert_fence(at);
        }
      }
    };
    // config.store_order_counter_fences: in this straight run, which register holds a word loaded
    // from D(rB) (lwz) or that word plus a constant (addi/addic), and how many shared stores ran.
    struct CounterSource {
      u32 base = 0;  // 0 = none (r0 is never a load base)
      u32 disp = 0;
    };
    std::array<CounterSource, 32> counter_loaded{}, counter_bumped{};
    int counter_stores = 0;
    const auto counter_reset = [&] {
      counter_loaded.fill({});
      counter_bumped.fill({});
      counter_stores = 0;
    };
    const auto counter_step = [&](const ppc_insn& in, u32 address, const u32* word, size_t at) {
      if (EndsStraightRun(in)) {
        counter_reset();
        return;
      }
      const std::string_view name = in.opcode->name;
      if (IsSharedStore(in)) {
        const CounterSource& bumped = counter_bumped[in.operands[0] & 31];
        if (name == "stw" && counter_stores > 0 && bumped.base == in.operands[2] &&
            bumped.disp == in.operands[1]) {
          insert_fence(at);  // the count goes out after the stores before it
        }
        ++counter_stores;
      }
      const u32 rd = in.operands[0] & 31;
      CounterSource bump{};  // read before this instruction's own write clears its source (addi r11,r11,1)
      if ((name == "addi" || name == "addic") && in.operands[1] != 0) {
        bump = counter_loaded[in.operands[1] & 31];
      }
      const u32 defs = rex::codegen::detail::GetRegisterEffects(
                           rex::codegen::detail::DecodeInstruction(address, memory::load<be_u32>(word)))
                           .gpr_def;
      if (defs != 0) {
        for (u32 r = 0; r < 32; ++r) {
          const bool written = (defs >> r) & 1;
          if (written || (counter_loaded[r].base && (defs >> counter_loaded[r].base) & 1)) {
            counter_loaded[r] = {};
          }
          if (written || (counter_bumped[r].base && (defs >> counter_bumped[r].base) & 1)) {
            counter_bumped[r] = {};
          }
        }
      }
      if (name == "lwz" && in.operands[2] != 0 && in.operands[2] != rd) {
        counter_loaded[rd] = {in.operands[2], in.operands[1]};
      } else if (bump.base != 0 && bump.base != rd) {
        counter_bumped[rd] = bump;
      }
    };
    // config.load_order_acquire_fences: in a straight run, track non-stack word loads (lwz/lwa/ld)
    // and CR fields set by comparing two distinct words from the same base register (ring head vs
    // tail, write count vs read count, write ptr vs read ptr). On a conditional branch testing that
    // CR field, emit an acquire fence so weakly ordered hosts (ARM64) cannot hoist payload loads
    // above the synchronization check.
    const auto insert_acquire_fence = [&](size_t at) {
      if (body.compare(at, kAcquireFence.size(), kAcquireFence) != 0) {
        body.insert(at, kAcquireFence);
      }
    };
    const auto append_acquire_fence = [&] {
      if (!body.ends_with(kAcquireFence)) {
        body.append(kAcquireFence);
      }
    };
    std::array<CounterSource, 32> acq_loaded{};
    std::array<bool, 32> acq_pair_diff{};
    std::array<bool, 8> acq_cr_pair{};
    const auto acq_reset = [&] {
      acq_loaded.fill({});
      acq_pair_diff.fill(false);
      acq_cr_pair.fill(false);
    };
    const auto is_same_base_pair = [&](u32 ra, u32 rb) {
      const auto& a = acq_loaded[ra & 31];
      const auto& b = acq_loaded[rb & 31];
      return a.base != 0 && a.base == b.base && a.disp != b.disp;
    };
    const auto acquire_step = [&](const ppc_insn& in, u32 address, const u32* word, size_t at) {
      const int in_id = ResolveID(in);
      if (in_id == PPC_INST_SYNC || in_id == PPC_INST_LWSYNC || in_id == PPC_INST_EIEIO ||
          in_id == PPC_INST_ISYNC) {
        acq_reset();
        return;
      }
      switch (in_id) {
        case PPC_INST_BEQ:
        case PPC_INST_BNE:
        case PPC_INST_BLT:
        case PPC_INST_BGE:
        case PPC_INST_BGT:
        case PPC_INST_BLE:
          if (acq_cr_pair[in.operands[0] & 7]) {
            if (in.operands[1] <= address) {
              append_acquire_fence();
            } else {
              insert_acquire_fence(at);
            }
          }
          acq_reset();
          return;
        case PPC_INST_BEQLR:
        case PPC_INST_BNELR:
        case PPC_INST_BLTLR:
        case PPC_INST_BGELR:
        case PPC_INST_BGTLR:
        case PPC_INST_BLELR:
          if (acq_cr_pair[in.operands[0] & 7]) {
            append_acquire_fence();
          }
          acq_reset();
          return;
        case PPC_INST_BNECTR:
          if (acq_cr_pair[in.operands[0] & 7]) {
            insert_acquire_fence(at);
          }
          acq_reset();
          return;
        default:
          break;
      }
      if (EndsStraightRun(in)) {
        acq_reset();
        return;
      }

      const std::string_view name = in.opcode->name;
      bool new_pair_diff = false;
      CounterSource mr_src{};
      if (in_id == PPC_INST_CMPW || in_id == PPC_INST_CMPLW || in_id == PPC_INST_CMPD ||
          in_id == PPC_INST_CMPLD) {
        acq_cr_pair[in.operands[0] & 7] = is_same_base_pair(in.operands[1], in.operands[2]);
      } else if (in_id == PPC_INST_CMPWI || in_id == PPC_INST_CMPLWI || in_id == PPC_INST_CMPDI ||
                 in_id == PPC_INST_CMPLDI) {
        acq_cr_pair[in.operands[0] & 7] =
            (in.operands[2] == 0 && acq_pair_diff[in.operands[1] & 31]);
      } else if (in_id == PPC_INST_SUBF || in_id == PPC_INST_SUBFC || in_id == PPC_INST_XOR) {
        new_pair_diff = is_same_base_pair(in.operands[1], in.operands[2]);
        if (name.ends_with('.')) {
          acq_cr_pair[0] = new_pair_diff;
        }
      } else if (in_id == PPC_INST_FCMPU || in_id == PPC_INST_FCMPO) {
        acq_cr_pair[in.operands[0] & 7] = false;
      } else if (name.ends_with('.')) {
        acq_cr_pair[0] = false;
      } else if (name == "mtcrf" || name == "mtocrf" || name == "mcrf" || name == "mcrxr" ||
                 name.starts_with("cr")) {
        acq_cr_pair.fill(false);
      }

      if (name == "mr") {
        mr_src = acq_loaded[in.operands[1] & 31];
      } else if (in_id == PPC_INST_OR && in.operands[1] == in.operands[2]) {
        mr_src = acq_loaded[in.operands[1] & 31];
      }

      const u32 defs = rex::codegen::detail::GetRegisterEffects(
                           rex::codegen::detail::DecodeInstruction(address, memory::load<be_u32>(word)))
                           .gpr_def;
      if (defs != 0) {
        for (u32 r = 0; r < 32; ++r) {
          const bool written = (defs >> r) & 1;
          if (written || (acq_loaded[r].base && ((defs >> acq_loaded[r].base) & 1))) {
            acq_loaded[r] = {};
          }
          if (written) {
            acq_pair_diff[r] = false;
          }
        }
      }

      const u32 rd = in.operands[0] & 31;
      if ((name == "lwz" || name == "lwa" || name == "ld") && in.operands[2] != 0 &&
          in.operands[2] != 1 && in.operands[2] != rd) {
        acq_loaded[rd] = {in.operands[2], in.operands[1]};
      } else if (mr_src.base != 0 && mr_src.base != rd) {
        acq_loaded[rd] = mr_src;
      } else if (new_pair_diff) {
        acq_pair_diff[rd] = true;
      }

      if ((name == "stw" || name == "std") && in.operands[2] != 0) {
        for (u32 r = 0; r < 32; ++r) {
          if (acq_loaded[r].base == in.operands[2] && acq_loaded[r].disp == in.operands[1]) {
            acq_loaded[r] = {};
          }
        }
      }
    };

    for (const auto& block : GetBlocks()) {
      if (restart) {
        break;
      }
      auto block_base = block.base;
      prev_falls_through = prev_falls_through && block.base == prev_end;
      forwarding.Invalidate();
      order_reset();
      counter_reset();
      acq_reset();
      auto block_end = block.GetEnd();
      auto* data = reinterpret_cast<const u32*>(ctx.binary.Translate(block.base));
      if (!data) {
        REXCG_WARN("Block 0x{:08X} in function 0x{:08X} has no mapped data, skipping", block.base,
                   GetBase());
        prev_falls_through = false;
        continue;
      }

      bool have_cached_insn = false;
      ppc_insn cached_insn;

      while (block_base < block_end && !restart) {
        if (labels.find(block_base) != labels.end() && emitted_labels.insert(block_base).second) {
          EmitPrintln(body, "loc_{:X}:", block_base);
          if (ctx.config.non_volatile_memory && spin_barrier_labels.contains(block_base)) {
            EmitPrintln(body, "\tREX_SPIN_BARRIER();");
          }
          if (ctx.config.load_order_acquire_fences && spin_exit_labels.contains(block_base)) {
            append_acquire_fence();
          }
          CSRState entry = CSRState::kUnknown;
          if (!unknown_labels.contains(block_base)) {
            std::optional<CSRState> joined;
            const auto add = [&joined](CSRState state) {
              joined = joined && *joined != state ? CSRState::kUnknown : state;
            };
            if (prev_falls_through) {
              add(csr_state);
            }
            if (const auto pending = pending_entries.find(block_base);
                pending != pending_entries.end()) {
              add(pending->second);
            }
            if (joined) {
              entry = *joined;
            }
          }
          csr_state = entry;
          label_entries[block_base] = entry;
          forwarding.Invalidate();
          order_reset();
          counter_reset();
          acq_reset();
        }
        const size_t text_mark = body.size();

        active_jt = nullptr;
        auto st_it = ctx.config.switch_tables.find(block_base);
        if (st_it != ctx.config.switch_tables.end()) {
          active_jt = &st_it->second;
        }

        if (have_cached_insn) {
          insn = cached_insn;
          have_cached_insn = false;
        } else {
          Disassemble(data, 4, block_base, insn);
        }

        ppc_insn next_insn;
        const u32 next_address = block_base + 4;
        const bool can_peek = next_address < block_end && !generate_seh &&
                              !labels.contains(next_address) &&
                              !ctx.config.mid_asm_hooks.contains(block_base) &&
                              !ctx.config.mid_asm_hooks.contains(next_address) &&
                              !ctx.config.switch_tables.contains(next_address) &&
                              !ctx.config.code_patch_words.contains(block_base) &&
                              !ctx.config.code_patch_words.contains(next_address);
        if (can_peek) {
          Disassemble(data + 1, 4, next_address, next_insn);
        }

        u32 consumed = 1;
        if (insn.opcode == nullptr) {
          forwarding.Invalidate();
          EmitPrintln(body, "\t// {}", std::string_view{insn.op_str});
          if (*data != 0)
            REXCG_WARN("Unable to decode instruction {:X} at {:X}", *data, block_base);
        } else {
          EmitPrintln(body, "\t// {} {}", insn.opcode->name, std::string_view{insn.op_str});

          auto hook_it = ctx.config.mid_asm_hooks.find(block_base);
          bool has_hook_before =
              (hook_it != ctx.config.mid_asm_hooks.end() && !hook_it->second.after_instruction);

          int id = ResolveID(insn);
          BuilderContext builder_ctx{body,       ctx,  *this,           insn,
                                     block_base, data, local_variables, csr_state,
                                     active_jt,  &mmio};

          builder_ctx.next = can_peek && next_insn.opcode ? &next_insn : nullptr;
          builder_ctx.forwarding = ctx.config.forward_stack_stores ? &forwarding : nullptr;
          builder_ctx.seh_scoped = generate_seh;

          if (has_hook_before) {
            forwarding.Invalidate();
            builder_ctx.EmitMidAsmHook();
          }

          // A built-in game patch: the patched instruction behind its switch, else the original.
          const auto patch_it = ctx.config.code_patch_words.find(block_base);
          const bool patched = patch_it != ctx.config.code_patch_words.end();
          if (patched) {
            forwarding.Invalidate();
            bool first = true;
            for (const auto& [index, word] : patch_it->second) {
              EmitPrintln(body, "\t{}if (rex_code_patch_{}.load(std::memory_order_relaxed)) {{",
                          first ? "" : "} else ", index);
              first = false;
              // Neighbours stay the image's (some builders look back for a pattern); only this word changes.
              u32 window[8];
              std::memcpy(window, data - 3, sizeof(window));
              window[3] = rex::byte_swap(word);
              ppc_insn patched_insn;
              Disassemble(&window[3], 4, block_base, patched_insn);
              if (!patched_insn.opcode) {
                REXCG_WARN("Patch word {:08X} at 0x{:X} does not decode", word, block_base);
                EmitPrintln(body, "\t// undecodable patched word {:08X}", word);
                continue;
              }
              EmitPrintln(body, "\t// patched: {} {}", patched_insn.opcode->name,
                          std::string_view{patched_insn.op_str});
              CSRState patched_csr = csr_state;
              BuilderContext patched_ctx{body,       ctx,       *this,           patched_insn,
                                         block_base, &window[3], local_variables, patched_csr,
                                         active_jt,  &mmio};
              patched_ctx.seh_scoped = generate_seh;
              if (!DispatchInstruction(ResolveID(patched_insn), patched_ctx)) {
                REXCG_WARN("Unrecognized patched instruction at 0x{:X}: {}", block_base,
                           patched_insn.opcode->name);
              }
            }
            EmitPrintln(body, "\t}} else {{");
          } else {
            forwarding.OnInstruction(insn, id);
          }

          if (!DispatchInstruction(id, builder_ctx)) {
            REXCG_WARN("Unrecognized instruction at 0x{:X}: {}", block_base, insn.opcode->name);
          }
          if (patched) {
            EmitPrintln(body, "\t}}");
            csr_state = CSRState::kUnknown;
            forwarding.Invalidate();
          }

          if (hook_it != ctx.config.mid_asm_hooks.end() && hook_it->second.after_instruction) {
            builder_ctx.EmitMidAsmHook();
            forwarding.Invalidate();
          }

          consumed = builder_ctx.consumed;
          if (consumed == 2) {
            forwarding.OnInstruction(next_insn, ResolveID(next_insn));
          }
        }

        const std::string_view emitted = std::string_view(body).substr(text_mark);
        for (size_t at = emitted.find("goto loc_"); at != std::string_view::npos;
             at = emitted.find("goto loc_", at + 1)) {
          u32 target = 0;
          const char* digits = emitted.data() + at + 9;
          std::from_chars(digits, emitted.data() + emitted.size(), target, 16);
          if (const auto entry = label_entries.find(target); entry != label_entries.end()) {
            if (entry->second != CSRState::kUnknown && entry->second != csr_state) {
              unknown_labels.insert(target);
              restart = true;
            }
          } else if (const auto pending = pending_entries.find(target);
                     pending != pending_entries.end()) {
            if (pending->second != csr_state) {
              pending->second = CSRState::kUnknown;
            }
          } else {
            pending_entries.emplace(target, csr_state);
          }
        }

        if (ctx.config.store_order_fences) {
          if (insn.opcode == nullptr) {
            order_reset();
          } else {
            order_step(insn, text_mark);
            if (consumed == 2) {
              order_step(next_insn, text_mark);  // a fused pair is one statement: fence goes before it
            }
          }
        }
        if (ctx.config.store_order_counter_fences) {
          if (insn.opcode == nullptr) {
            counter_reset();
          } else {
            counter_step(insn, block_base, data, text_mark);
            if (consumed == 2) {
              counter_step(next_insn, block_base + 4, data + 1, text_mark);
            }
          }
        }
        if (ctx.config.load_order_acquire_fences) {
          if (insn.opcode == nullptr) {
            acq_reset();
          } else {
            acquire_step(insn, block_base, data, text_mark);
            if (consumed == 2) {
              acquire_step(next_insn, block_base + 4, data + 1, text_mark);
            }
            if (spin_exit_after_branch.contains(block_base + 4 * (consumed - 1))) {
              append_acquire_fence();
            }
          }
        }

        prev_falls_through =
            insn.opcode == nullptr ||
            FallsThrough(ctx.graph, rex::codegen::detail::DecodeInstruction(
                                        block_base + 4 * (consumed - 1),
                                        memory::load<be_u32>(data + consumed - 1)));
        if (consumed == 1 && can_peek) {
          cached_insn = next_insn;
          have_cached_insn = true;
        }
        block_base += 4 * consumed;
        data += consumed;
      }
      if (restart) {
        break;
      }
      prev_end = block_end;

      const bool has_fall_through = GetFallThroughs().contains(block_end);
      const auto last = block.size > 0 ? rex::codegen::detail::DecodeInstruction(
                                             block_end - 4, memory::load<be_u32>(data - 1))
                                       : rex::codegen::detail::Instruction{};
      if ((has_fall_through || !IsWithinBounds(block_end)) && block.size > 0 &&
          FallsThrough(ctx.graph, last)) {
        BuilderContext builder_ctx{
            body, ctx, *this, insn, block_end, data, local_variables, csr_state, nullptr, &mmio};
        const FunctionNode* next = ctx.graph.GetFunction(block_end);
        if (has_fall_through) {
          builder_ctx.EmitFunctionCall(block_end);
          EmitPrintln(body, "\treturn;");
        } else if (next && !next->IsImport()) {
          builder_ctx.EmitCallToFunction(*next);
          EmitPrintln(body, "\treturn;");
        } else if (last.opcode != rex::codegen::detail::Opcode::bl &&
                   last.opcode != rex::codegen::detail::Opcode::bla) {
          REXCG_WARN("0x{:08X} runs off its end into 0x{:08X}, which is not a function", GetBase(),
                     block_end);
        }
        prev_falls_through = false;
      }
    }
  } while (restart);

  if (generate_seh) {
    EmitPrintln(body, "\t\t}} REX_SEH_CATCH_ALL {{");
    EmitPrintln(body, "\t\t\tREXLOG_WARN(\"SEH exception caught in sub_{:08X}\");", GetBase());

    if (seh_info->frame_size > 0) {
      EmitPrintln(body, "\t\t\tctx.r12.s64 = ctx.r31.s64 + {};  // Establisher frame pointer",
                  seh_info->frame_size);
    }

    for (auto it = seh_info->scopes.rbegin(); it != seh_info->scopes.rend(); ++it) {
      const auto& scope = *it;
      if (scope.filter == 0 && scope.handler != 0) {
        ctx.Reference(std::format("sub_{:08X}", scope.handler));
        EmitPrintln(body, "\t\t\tsub_{:08X}(ctx, base);  // __finally handler", scope.handler);
      }
    }

    for (u32 restore_helper : seh_info->restore_helpers) {
      auto* restore_fn = ctx.graph.GetFunction(restore_helper);
      if (restore_fn && !restore_fn->GetName().empty()) {
        ctx.Reference(restore_fn->GetName());
        EmitPrintln(body, "\t\t\t{}(ctx, base);  // Restore caller registers",
                    restore_fn->GetName());
      }
    }

    EmitPrintln(body, "\t\t\tREX_SEH_RETHROW;");
    EmitPrintln(body, "\t\t}} REX_SEH_END");
    EmitPrintln(body, "\t}}\n");
  } else {
    EmitPrintln(body, "}}\n");
  }

  ExpandRegisterSync(body, local_variables);

  if (local_variables.ctr)
    EmitPrintln(out, "\tPPCRegister ctr{{}};");
  if (local_variables.xer)
    EmitPrintln(out, "\tPPCXERRegister xer{{}};");
  if (local_variables.reserved)
    EmitPrintln(out, "\tPPCRegister reserved{{}};");

  for (size_t i = 0; i < 8; i++) {
    if (local_variables.cr[i])
      EmitPrintln(out, "\tPPCCRRegister cr{}{{}};", i);
  }

  for (size_t i = 0; i < 32; i++) {
    if (local_variables.r[i])
      EmitPrintln(out, "\tPPCRegister r{}{{}};", i);
  }

  for (size_t i = 0; i < 32; i++) {
    if (local_variables.f[i])
      EmitPrintln(out, "\tPPCRegister f{}{{}};", i);
  }

  for (size_t i = 0; i < 128; i++) {
    if (local_variables.v[i])
      EmitPrintln(out, "\tPPCVRegister v{}{{}};", i);
  }

  if (local_variables.env)
    EmitPrintln(out, "\tPPCContext env{{}};");
  if (local_variables.temp)
    EmitPrintln(out, "\tPPCRegister temp{{}};");
  if (local_variables.v_temp)
    EmitPrintln(out, "\tPPCVRegister vTemp{{}};");
  if (local_variables.ea)
    EmitPrintln(out, "\tu32 ea{{}};");

  for (u8 i = 0; i < local_variables.fwd; ++i) {
    EmitPrintln(out, "\tPPCRegister fwd{}{{}};", i);
  }

  if (generate_seh) {
    EmitPrintln(out, "\tREX_SEH_TRY {{");
    constexpr std::string_view kReturn = "return;";
    constexpr std::string_view kSEHReturn = "REX_SEH_RETURN;";
    for (size_t at = body.find(kReturn); at != std::string::npos;
         at = body.find(kReturn, at + kSEHReturn.size())) {
      body.replace(at, kReturn.size(), kSEHReturn);
    }
    std::string indented_body;
    indented_body.reserve(body.size() + body.size() / 20);
    for (size_t i = 0; i < body.size(); ++i) {
      indented_body += body[i];
      if (body[i] == '\n' && i + 1 < body.size() && body[i + 1] == '\t') {
        indented_body += '\t';
      }
    }
    out += indented_body;
  } else {
    out += body;
  }

  return out;
}

FunctionNode* FunctionGraph::AddFunction(u32 base, u32 size, FunctionAuthority authority,
                                         bool has_xrefs) {
  auto it = tables_->functions.find(base);
  if (it != tables_->functions.end()) {
    FunctionNode* existing = it->second.get();

    if (existing->GetAuthority() >= authority) {
      REXCG_TRACE(
          "FunctionGraph: ignoring add of 0x{:08X} ({}), existing has higher authority ({})", base,
          AuthorityName(authority), AuthorityName(existing->GetAuthority()));
      return existing;
    }

    REXCG_DEBUG("FunctionGraph: replacing 0x{:08X} ({}) with ({})", base,
                AuthorityName(existing->GetAuthority()), AuthorityName(authority));
  }

  auto node = std::make_unique<FunctionNode>(base, size, authority);
  FunctionNode* node_ptr = node.get();
  tables_->functions[base] = std::move(node);
  tables_->functions_by_base[base] = node_ptr;
  tables_->no_return.reset();
  tables_->pending_discovery.push_back(base);

  tables_->function_has_xrefs[base] = has_xrefs;

  NotifyFunctionAdded(node_ptr);

  return node_ptr;
}

FunctionNode* FunctionGraph::AddFunction(u32 base, u32 size, FunctionAuthority authority,
                                         std::string_view name, bool has_xrefs) {
  auto* node = AddFunction(base, size, authority, has_xrefs);
  if (node && !name.empty()) {
    node->SetName(std::string(name));
  }
  return node;
}

namespace {

using rex::codegen::detail::Instruction;
using rex::codegen::detail::Opcode;

/** Finds the fixed point of the functions that never return. */
class NoReturnSolver {
 public:
  explicit NoReturnSolver(const FunctionGraph& graph) : graph_(graph) {}

  /** Computes the entry points of the functions that never return. */
  std::unordered_set<u32> Solve(u32 jobs = 1) {
    std::vector<const FunctionNode*> candidates;
    candidates.reserve(graph_.GetFunctionCount());
    for (const auto& [base, node] : graph_.GetFunctions()) {
      if (node->IsImport() || !node->IsSealed() || node->GetInstructions().empty())
        continue;
      candidates.push_back(node.get());
    }

    std::vector<Flow> flows(candidates.size());
    ParallelForRange(
        candidates.size(), jobs,
        [&](size_t begin, size_t end) {
          for (size_t i = begin; i < end; ++i) {
            const FunctionNode* node = candidates[i];
            flows[i].node = node;
            flows[i].insns.assign(node->GetInstructions().begin(), node->GetInstructions().end());
            std::ranges::sort(flows[i].insns, {}, &Instruction::address);
          }
        },
        64);

    std::vector<u8> is_no_return(flows.size(), 0);
    std::vector<u8> wave_found(flows.size(), 0);
    for (bool changed = true; changed;) {
      changed = false;
      ParallelForRange(
          flows.size(), jobs,
          [&](size_t begin, size_t end) {
            std::vector<u8> seen;
            std::vector<size_t> stack;
            for (size_t i = begin; i < end; ++i) {
              if (!is_no_return[i] && !MayReturn(flows[i], seen, stack)) {
                wave_found[i] = 1;
              } else {
                wave_found[i] = 0;
              }
            }
          },
          64);
      for (size_t i = 0; i < flows.size(); ++i) {
        if (wave_found[i]) {
          is_no_return[i] = 1;
          no_return_.insert(flows[i].node->GetBase());
          changed = true;
        }
      }
    }
    return std::move(no_return_);
  }

 private:
  struct Flow {
    const FunctionNode* node;
    std::vector<const Instruction*> insns;
  };

  bool Returns(u32 target) const {
    return !graph_.IsDeclaredNoReturn(target) && !no_return_.contains(target);
  }

  /**
   * Reports whether any path from the entry leaves the function by a return, by a jump to a
   * function that returns or by a jump to an address no instruction of the function covers.
   */
  bool MayReturn(const Flow& flow, std::vector<u8>& seen, std::vector<size_t>& stack) const {
    const auto& insns = flow.insns;
    const u32 base = flow.node->GetBase();
    seen.assign(insns.size(), 0);
    stack.clear();

    const auto find = [&](u32 addr) {
      const auto it = std::ranges::lower_bound(insns, addr, {}, &Instruction::address);
      return it != insns.end() && (*it)->address == addr ? it - insns.begin() : -1;
    };
    const auto visit_target = [&](u32 target) {
      if (!Returns(target))
        return false;
      if (target != base && graph_.GetFunction(target))
        return true;
      const auto at = find(target);
      if (at < 0)
        return true;
      stack.push_back(static_cast<size_t>(at));
      return false;
    };

    if (visit_target(base))
      return true;
    while (!stack.empty()) {
      const size_t at = stack.back();
      stack.pop_back();
      if (seen[at])
        continue;
      seen[at] = 1;

      const Instruction& insn = *insns[at];
      const u32 next = insn.address + 4;
      switch (insn.opcode) {
        case Opcode::b:
        case Opcode::ba:
          if (!insn.branch_target || visit_target(*insn.branch_target))
            return true;
          break;
        case Opcode::bl:
        case Opcode::bla:
          if (insn.branch_target && !Returns(*insn.branch_target))
            break;
          if (find(next) < 0 && !graph_.GetFunction(next))
            break;
          if (visit_target(next))
            return true;
          break;
        case Opcode::bc:
        case Opcode::bca:
          if (!insn.branch_target || visit_target(*insn.branch_target) ||
              (!insn.IsBranchAlways() && visit_target(next))) {
            return true;
          }
          break;
        case Opcode::bclr:
          return true;
        case Opcode::bcctr: {
          if (!insn.IsBranchAlways())
            return true;
          const auto& tables = flow.node->GetJumpTables();
          const auto table = std::ranges::find(tables, insn.address, &JumpTable::bctr_address);
          if (table == tables.end())
            return true;
          for (u32 target : table->targets) {
            if (visit_target(target))
              return true;
          }
          break;
        }
        default:
          if (!insn.IsTrapAlways() && visit_target(next))
            return true;
          break;
      }
    }
    return false;
  }

  const FunctionGraph& graph_;
  std::unordered_set<u32> no_return_;
};

}  // namespace

void FunctionGraph::PrepareNoReturn(u32 jobs) const {
  if (!tables_->no_return) {
    tables_->no_return = NoReturnSolver(*this).Solve(jobs);
  }
}

bool FunctionGraph::IsNoReturn(u32 entry) const {
  if (IsDeclaredNoReturn(entry))
    return true;
  if (!GetFunction(entry))
    return false;
  if (!tables_->no_return)
    tables_->no_return = NoReturnSolver(*this).Solve();
  return tables_->no_return->contains(entry);
}

void FunctionGraph::DeclareNoReturn(u32 address) {
  tables_->declared_no_return.insert(address);
  tables_->no_return.reset();
}

FunctionNode* FunctionGraph::AddImportFunction(u32 address, std::string_view resolved_name,
                                               u32 size) {
  auto* node = AddFunction(address, size, FunctionAuthority::kImport, resolved_name, true);
  REXCG_TRACE("FunctionGraph: added import function 0x{:08X} -> {}", address, resolved_name);
  return node;
}

FunctionNode* FunctionGraph::GetFunction(u32 entry_point) {
  auto it = tables_->functions.find(entry_point);
  return it != tables_->functions.end() ? it->second.get() : nullptr;
}

const FunctionNode* FunctionGraph::GetFunction(u32 entry_point) const {
  auto it = tables_->functions.find(entry_point);
  return it != tables_->functions.end() ? it->second.get() : nullptr;
}

bool FunctionGraph::RemoveFunction(u32 entry_point) {
  auto it = tables_->functions.find(entry_point);
  if (it == tables_->functions.end()) {
    return false;
  }
  REXCG_TRACE("FunctionGraph: removing absorbed function 0x{:08X}", entry_point);
  tables_->functions_by_base.erase(entry_point);
  tables_->functions.erase(it);
  tables_->no_return.reset();
  tables_->function_has_xrefs.erase(entry_point);
  return true;
}

std::vector<u32> FunctionGraph::TakeDiscoverableFunctions() {
  std::vector<u32> queued;
  queued.swap(tables_->pending_discovery);
  if (queued.empty()) {
    return queued;
  }
  if (queued.size() == 1) {
    const FunctionNode* node = GetFunction(queued[0]);
    if (!node || !node->CanDiscover()) {
      queued.clear();
    }
    return queued;
  }
  std::sort(queued.begin(), queued.end());
  queued.erase(std::unique(queued.begin(), queued.end()), queued.end());
  std::vector<u32> result;
  result.reserve(queued.size());
  for (u32 base : queued) {
    const FunctionNode* node = GetFunction(base);
    if (node && node->CanDiscover()) {
      result.push_back(base);
    }
  }
  return result;
}

FunctionNode* FunctionGraph::GetFunctionContaining(u32 addr) {
  auto it = tables_->functions_by_base.upper_bound(addr);
  if (it != tables_->functions_by_base.begin()) {
    --it;
    if (it->second->ContainsAddress(addr)) {
      return it->second;
    }
  }
  return nullptr;
}

const FunctionNode* FunctionGraph::GetFunctionContaining(u32 addr) const {
  auto it = tables_->functions_by_base.upper_bound(addr);
  if (it != tables_->functions_by_base.begin()) {
    --it;
    if (it->second->ContainsAddress(addr)) {
      return it->second;
    }
  }
  return nullptr;
}

bool FunctionGraph::IsEntryPoint(u32 addr) const {
  return tables_->functions.contains(addr);
}

bool FunctionGraph::IsImport(u32 addr) const {
  auto it = tables_->functions.find(addr);
  return it != tables_->functions.end() && it->second->GetAuthority() == FunctionAuthority::kImport;
}

std::vector<FunctionNode*> FunctionGraph::GetPendingFunctions() {
  std::vector<FunctionNode*> result;
  for (auto& [base, node] : tables_->functions) {
    if (node->IsPending()) {
      result.push_back(node.get());
    }
  }
  return result;
}

std::vector<FunctionNode*> FunctionGraph::GetSealedFunctions() {
  std::vector<FunctionNode*> result;
  for (auto& [base, node] : tables_->functions) {
    if (node->IsSealed()) {
      result.push_back(node.get());
    }
  }
  return result;
}

size_t FunctionGraph::GetPendingCount() const {
  size_t count = 0;
  for (const auto& [base, node] : tables_->functions) {
    if (node->IsPending())
      ++count;
  }
  return count;
}

size_t FunctionGraph::GetSealedCount() const {
  size_t count = 0;
  for (const auto& [base, node] : tables_->functions) {
    if (node->IsSealed())
      ++count;
  }
  return count;
}

void FunctionGraph::SetFunctionName(u32 entry, std::string name) {
  if (auto* node = GetFunction(entry)) {
    node->SetName(std::move(name));
  }
}

void FunctionGraph::SetFunctionMillicode(u32 entry, MillicodeEntry millicode) {
  if (auto* node = GetFunction(entry)) {
    node->SetMillicode(millicode);
  }
}

void FunctionGraph::SetFunctionHasExceptionHandler(u32 entry, bool val) {
  if (auto* node = GetFunction(entry)) {
    node->SetHasExceptionHandler(val);
  }
}

void FunctionGraph::SetFunctionExceptionInfo(u32 entry, ExceptionInfo info) {
  if (auto* node = GetFunction(entry)) {
    node->SetExceptionInfo(std::move(info));
  }
}

void FunctionGraph::AddBlockToFunction(u32 entry, Block block) {
  if (auto* node = GetFunction(entry)) {
    node->AddBlock(block);
  }
}

void FunctionGraph::AddLabelToFunction(u32 entry, u32 label) {
  if (auto* node = GetFunction(entry)) {
    node->AddLabel(label);
  }
}

void FunctionGraph::AddCallToFunction(u32 entry, u32 site, CallTarget target) {
  if (auto* node = GetFunction(entry)) {
    node->AddCall(site, std::move(target));
  }
}

void FunctionGraph::AddTailCallToFunction(u32 entry, u32 site, CallTarget target) {
  if (auto* node = GetFunction(entry)) {
    node->AddTailCall(site, std::move(target));
  }
}

void FunctionGraph::AddJumpTableToFunction(u32 entry, JumpTable jt) {
  if (auto* node = GetFunction(entry)) {
    node->AddJumpTable(std::move(jt));
  }
}

void FunctionGraph::AddUnresolvedJumpToFunction(u32 entry, u32 site, u32 target, bool is_call,
                                                bool conditional) {
  auto* node = GetFunction(entry);
  if (!node)
    return;

  if (auto* target_fn = GetFunction(target)) {
    if (is_call) {
      node->AddCall(site, CallTarget::MakeFunction(target_fn));
    } else {
      node->AddTailCall(site, CallTarget::MakeFunction(target_fn));
    }
    REXCG_TRACE("FunctionGraph: immediately resolved 0x{:08X}->0x{:08X} as {} to {}", site, target,
                is_call ? "call" : "tail call", target_fn->GetName());
    return;
  }

  if (IsImport(target)) {
    auto* import_node = GetFunction(target);
    const std::string& import_name = import_node->GetName();
    if (is_call) {
      node->AddCall(site, CallTarget::MakeImport(target, import_name));
    } else {
      node->AddTailCall(site, CallTarget::MakeImport(target, import_name));
    }
    REXCG_TRACE("FunctionGraph: immediately resolved 0x{:08X}->0x{:08X} as {} to import {}", site,
                target, is_call ? "call" : "tail call", import_name);
    return;
  }

  node->AddUnresolvedJump(site, target, is_call, conditional);
  tables_->unresolved_by_target[target].push_back(entry);
  REXCG_TRACE("FunctionGraph: added unresolved {} 0x{:08X}->0x{:08X} to function 0x{:08X}",
              is_call ? "call" : "jump", site, target, entry);
}

size_t FunctionGraph::TryResolveFunction(u32 entry) {
  auto* node = GetFunction(entry);
  if (!node || node->IsSealed())
    return 0;

  size_t resolved = 0;

  // Copy, since resolution modifies the list.
  auto jumps = node->GetUnresolvedJumps();

  REXCG_TRACE("FunctionGraph::TryResolveFunction 0x{:08X}: {} unresolved jumps", entry,
              jumps.size());

  for (const auto& jump : jumps) {
    if (node->TryResolveAsInternalLabel(jump.target)) {
      REXCG_TRACE("  0x{:08X}->0x{:08X}: resolved as internal label", jump.site, jump.target);
      node->RemoveUnresolvedJump(jump.site);
      resolved++;
      continue;
    }

    if (auto* target_fn = GetFunction(jump.target)) {
      REXCG_TRACE("  0x{:08X}->0x{:08X}: resolved as {} to function {}", jump.site, jump.target,
                  jump.is_call ? "call" : "tail call", target_fn->GetName());
      if (jump.is_call) {
        node->AddCall(jump.site, CallTarget::MakeFunction(target_fn));
      } else {
        node->AddTailCall(jump.site, CallTarget::MakeFunction(target_fn));
      }
      node->RemoveUnresolvedJump(jump.site);
      resolved++;
      continue;
    }

    if (IsImport(jump.target)) {
      auto* import_node = GetFunction(jump.target);
      const std::string& import_name = import_node->GetName();
      REXCG_TRACE("  0x{:08X}->0x{:08X}: resolved as {} to import {}", jump.site, jump.target,
                  jump.is_call ? "call" : "tail call", import_name);
      if (jump.is_call) {
        node->AddCall(jump.site, CallTarget::MakeImport(jump.target, import_name));
      } else {
        node->AddTailCall(jump.site, CallTarget::MakeImport(jump.target, import_name));
      }
      node->RemoveUnresolvedJump(jump.site);
      resolved++;
      continue;
    }

    REXCG_TRACE("  0x{:08X}->0x{:08X}: unresolved", jump.site, jump.target);
  }

  return resolved;
}

void FunctionGraph::AbsorbRegionIntoFunction(u32 entry, u32 region_base, u32 region_size) {
  if (auto* node = GetFunction(entry)) {
    node->AbsorbRegion(region_base, region_size);
  }
}

bool FunctionGraph::TrySealFunction(u32 entry) {
  auto* node = GetFunction(entry);
  if (!node || node->IsSealed())
    return false;

  if (node->CanSeal()) {
    node->Seal();
    return true;
  }
  return false;
}

size_t FunctionGraph::SealAllReady() {
  size_t sealed = 0;
  size_t could_not_seal = 0;
  for (auto& [base, node] : tables_->functions) {
    if (node->IsPending()) {
      if (node->CanSeal()) {
        node->Seal();
        sealed++;
      } else {
        could_not_seal++;
        REXCG_DEBUG("FunctionGraph::SealAllReady: 0x{:08X} ({}) cannot seal ({} unresolved)", base,
                    node->GetName(), node->GetUnresolvedJumps().size());
        for (const auto& jump : node->GetUnresolvedJumps()) {
          REXCG_DEBUG("  0x{:08X} -> 0x{:08X}", jump.site, jump.target);
        }
      }
    }
  }
  REXCG_DEBUG("FunctionGraph::SealAllReady: sealed {} functions, {} could not seal", sealed,
              could_not_seal);
  return sealed;
}

void FunctionGraph::SealAll() {
  std::vector<std::pair<u32, std::string>> errors;

  for (auto& [base, node] : tables_->functions) {
    if (node->IsSealed())
      continue;

    if (!node->CanSeal()) {
      std::string reason;
      if (node->IsRegistered()) {
        reason = "in kRegistered state (blocks not discovered)";
      } else if (node->GetBlocks().empty() && !node->IsImport()) {
        reason = "has 0 blocks (non-import)";
      } else if (!node->GetUnresolvedJumps().empty()) {
        reason = std::format("{} unresolved jumps", node->GetUnresolvedJumps().size());
      } else {
        reason = "unknown reason";
      }
      errors.emplace_back(base, std::format("{} (0x{:08X}): {}", node->GetName(), base, reason));
      continue;
    }

    node->Seal();
  }

  if (!errors.empty()) {
    std::string msg = std::format("SealAll: {} functions cannot be sealed:\n", errors.size());
    for (const auto& [addr, err] : errors) {
      msg += std::format("  - {}\n", err);
    }
    throw std::runtime_error(msg);
  }

  REXCG_TRACE("FunctionGraph::SealAll: all {} functions sealed", tables_->functions.size());
}

void FunctionGraph::RegisterChunk(u32 base, u32 size) {
  chunks_.emplace_back(base, size);
  REXCG_TRACE("FunctionGraph: registered chunk 0x{:08X}-0x{:08X}", base, base + size);
}

bool FunctionGraph::IsVacant(u32 from_addr, u32 target_addr) const {
  if (memory_reader_) {
    if (target_addr > from_addr) {
      auto val = memory_reader_(target_addr);
      if (val && *val == 0x00000000) {
        REXCG_TRACE("FunctionGraph::IsVacant: null dword at 0x{:08X} blocks vacancy", target_addr);
        return false;
      }
    }
  }

  for (const auto& [chunkBase, chunkSize] : chunks_) {
    if (target_addr >= chunkBase && target_addr < chunkBase + chunkSize) {
      REXCG_TRACE("FunctionGraph::IsVacant: chunk 0x{:08X}-0x{:08X} claims 0x{:08X}", chunkBase,
                  chunkBase + chunkSize, target_addr);
      return false;
    }
  }

  for (const auto& [base, node] : tables_->functions) {
    if (node->ContainsAddress(target_addr)) {
      if (IsMergeableEntryPoint(target_addr)) {
        REXCG_TRACE("FunctionGraph::IsVacant: 0x{:08X} is mergeable (GAP_FILL)", target_addr);
        continue;
      }
      REXCG_TRACE("FunctionGraph::IsVacant: 0x{:08X} is within protected function 0x{:08X}",
                  target_addr, base);
      return false;
    }
  }

  return true;
}

/**
 * Marks funclets as sharing the registers of their owner. MSVC compiles __finally and __except
 * bodies as funclets that run on the owner's frame with its non volatiles live, so a localized
 * copy would be zero. The scope table names each funclet, the only reliable test since every
 * prologue reads non volatiles to spill them. C++ EH cleanup and catch funclets run the same way.
 * A funclet with both an unwind entry and an inline bl entry is two nodes sharing one tail, so the
 * whole extent [base, end) is swept.
 */
size_t FunctionGraph::MarkFuncletRegisterSharing() {
  std::vector<std::pair<u32, u32>> ranges;

  for (auto& entry : tables_->functions) {
    auto& node = entry.second;
    const auto& info = node->GetExceptionInfo();
    if (!info || !info->HasInfo())
      continue;

    auto claim = [&](u32 addr) {
      auto it = addr ? tables_->functions.find(addr) : tables_->functions.end();
      if (it == tables_->functions.end())
        return;
      ranges.emplace_back(it->second->GetBase(), it->second->GetEnd());
    };

    if (const auto* seh = info->AsSEH()) {
      for (const auto& scope : seh->scopes) {
        claim(scope.handler);
        claim(scope.filter);
      }
    } else if (const auto* cxx = info->AsCxx()) {
      for (const auto& unwind : cxx->unwind_map) {
        claim(unwind.action);
      }
      for (const auto& try_block : cxx->try_blocks) {
        for (const auto& handler : try_block.handlers) {
          claim(handler.handler_address);
        }
      }
    }
  }

  if (ranges.empty())
    return 0;

  std::sort(ranges.begin(), ranges.end());
  size_t out = 0;
  for (size_t i = 1; i < ranges.size(); ++i) {
    if (ranges[i].first <= ranges[out].second) {
      ranges[out].second = std::max(ranges[out].second, ranges[i].second);
    } else {
      ranges[++out] = ranges[i];
    }
  }
  ranges.resize(out + 1);

  auto inside_funclet = [&](u32 addr) {
    auto it = std::upper_bound(ranges.begin(), ranges.end(), addr,
                               [](u32 a, const std::pair<u32, u32>& r) { return a < r.first; });
    if (it == ranges.begin())
      return false;
    return addr < std::prev(it)->second;
  };

  size_t marked = 0;
  for (const auto& [base, node] : tables_->functions) {
    if (inside_funclet(base) && !node->IsRegisterSharing()) {
      node->SetSharesRegisters(true);
      ++marked;
    }
  }

  return marked;
}

bool FunctionGraph::IsMergeableEntryPoint(u32 addr) const {
  auto it = tables_->functions.find(addr);
  if (it == tables_->functions.end()) {
    return false;
  }

  const FunctionNode* node = it->second.get();

  return node->GetAuthority() == FunctionAuthority::kGapFill;
}

/**
 * An import is always a call or tail call. A bl to the caller's own base is a recursive call and a
 * b to it loops to the start. An entry point of another function is a call or tail call even
 * inside a thunk's range. A target inside the caller is an internal label, which for a bl is a
 * rare PIC pattern.
 */
TargetType FunctionGraph::ClassifyTarget(u32 target, u32 caller_addr,
                                         bool is_call_instruction) const {
  const FunctionNode* caller_fn = GetFunctionContaining(caller_addr);

  if (IsImport(target)) {
    return TargetType::kImport;
  }

  if (is_call_instruction) {
    return IsEntryPoint(target) ? TargetType::kFunction : TargetType::kUnknown;
  }

  if (caller_fn && target == caller_fn->GetBase()) {
    return TargetType::kInternalLabel;
  }

  if (IsEntryPoint(target)) {
    return TargetType::kFunction;
  }

  if (caller_fn && caller_fn->ContainsAddress(target)) {
    return TargetType::kInternalLabel;
  }

  return TargetType::kUnknown;
}

void FunctionGraph::NotifyFunctionAdded(FunctionNode* new_function) {
  auto it = tables_->unresolved_by_target.find(new_function->GetBase());
  if (it == tables_->unresolved_by_target.end()) {
    return;
  }
  auto waiters = std::move(it->second);
  tables_->unresolved_by_target.erase(it);
  for (u32 waiter_base : waiters) {
    auto* node = GetFunction(waiter_base);
    if (node && node != new_function && node->IsPending()) {
      node->TryResolveAgainst(new_function);
    }
  }
}

}  // namespace rex::codegen
