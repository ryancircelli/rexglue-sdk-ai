/**
 * @file        codegen/phase_discover.cpp
 * @brief       Discover phase that iterates function block discovery
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "decoded_binary.h"
#include "function_scanner.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <unordered_set>
#include <utility>
#include <vector>

#include "pipeline.h"
#include "known_function.h"

#include "vtable_scanner.h"
#include <rex/logging/log_category.h>
#include "codegen_categories.h"

#include <rex/memory/endian.h>

#include <ppc.h>

namespace rex::codegen {

namespace {

bool IsInsideMillicodeRun(const FunctionGraph& graph, u32 addr) {
  const FunctionNode* node = graph.GetFunctionContaining(addr);
  return node && node->GetMillicode() && node->GetBase() != addr;
}

/**
 * Reports whether an external tail-branch target is a valid executable instruction eligible for
 * automatic function registration.
 */
bool CanRegisterTailTarget(const CodegenContext& ctx, u32 target) {
  const auto& graph = ctx.graph;
  const auto& binary = ctx.GetBinary();
  const auto& decoded = ctx.GetDecoded();

  if (graph.IsEntryPoint(target) || graph.IsImport(target))
    return false;
  if (binary.IsInImportExportRange(target))
    return false;
  if (IsInsideMillicodeRun(graph, target))
    return false;
  if (ctx.GetAnalysisState().invalid_instructions.contains(target))
    return false;
  if (!decoded.FindRegionContaining(target))
    return false;

  const auto* insn = decoded.FindInsn(target);
  if (!insn)
    return false;
  const u32 raw = static_cast<u32>(insn->code);
  if (raw == 0x00000000 || raw == 0xFFFFFFFF ||
      insn->opcode == rex::codegen::detail::Opcode::kUnknown) {
    return false;
  }
  return true;
}

const CodeRegion* FindCodeRegion(const std::vector<CodeRegion>& regions, u32 addr) {
  auto it = std::upper_bound(regions.begin(), regions.end(), addr,
                             [](u32 a, const CodeRegion& r) { return a < r.start; });
  if (it != regions.begin()) {
    --it;
    if (it->Contains(addr)) {
      return &(*it);
    }
  }
  return nullptr;
}

std::vector<std::pair<u32, u32>> BuildDiscoveredBlockIndex(const FunctionGraph& graph) {
  std::vector<std::pair<u32, u32>> ranges;
  ranges.reserve(graph.GetFunctionCount());
  for (const auto& [base, node] : graph.GetFunctions()) {
    const u32 func_end = base + node->GetSize();
    for (const auto& block : node->GetBlocks()) {
      const u32 start = std::max(block.base, base);
      const u32 end = std::min(block.GetEnd(), func_end);
      if (start < end) {
        ranges.emplace_back(start, end);
      }
    }
  }
  if (ranges.size() <= 1) {
    return ranges;
  }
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
  return ranges;
}

bool IsInsideBlockIndex(const std::vector<std::pair<u32, u32>>& ranges, u32 addr) {
  auto it = std::upper_bound(ranges.begin(), ranges.end(), addr,
                             [](u32 a, const std::pair<u32, u32>& r) { return a < r.first; });
  return it != ranges.begin() && addr < std::prev(it)->second;
}

void DiscoverFunction(CodegenContext& ctx, u32 func_addr,
                      const std::unordered_set<u32>& known_functions) {
  auto& graph = ctx.graph;
  auto& binary = ctx.GetBinary();
  auto& decoded = ctx.GetDecoded();

  auto* node = graph.GetFunction(func_addr);
  if (!node)
    return;

  if (!node->CanDiscover()) {
    REXCG_TRACE("Analyze: function 0x{:08X} already discovered, skipping", func_addr);
    return;
  }

  if (node->IsImport()) {
    node->DiscoverAsImport();
    return;
  }

  REXCG_TRACE("Analyze: discovering function 0x{:08X} ({})", func_addr, node->GetName());

  u32 pdata_size = 0;

  // CONFIG sizes are entry point hints, so only a declared size applies and PDATA is ignored.
  if (node->GetAuthority() == FunctionAuthority::kConfig) {
    pdata_size = node->GetSize();
    REXCG_TRACE("Analyze: 0x{:08X} is CONFIG, using declared size={}", func_addr, pdata_size);
  } else {
    auto pdata_it = ctx.scan.pdata_sizes.find(func_addr);
    if (pdata_it != ctx.scan.pdata_sizes.end()) {
      pdata_size = pdata_it->second;
      REXCG_TRACE("Analyze: 0x{:08X} using PDATA size={}", func_addr, pdata_size);
    }
  }

  const CodeRegion* region = FindCodeRegion(ctx.scan.code_regions, func_addr);
  if (!region) {
    REXCG_WARN("Analyze: function 0x{:08X} not in any code region", func_addr);
    return;
  }

  auto result = DiscoverBlocks(decoded, ctx.GetLimits(), func_addr, *region, known_functions,
                               pdata_size, &ctx.GetConfig().switch_tables);

  if (pdata_size == 0) {
    const auto auth = node->GetAuthority();
    std::optional<u32> cut;
    if (auth == FunctionAuthority::kGapFill || auth == FunctionAuthority::kVTable ||
        auth == FunctionAuthority::kDiscovered) {
      cut = FindForwardThunkCut(result, decoded, func_addr);
      if (cut) {
        REXCG_TRACE("Discover: cut forward thunk sub_{:08X} at 0x{:08X} (size={})", func_addr,
                    *cut, *cut - func_addr);
      }
    }
    if (!cut && auth == FunctionAuthority::kGapFill) {
      cut = FindReturnCut(result, func_addr);
      if (cut) {
        REXCG_TRACE("GapFill: cut sub_{:08X} after the exit at 0x{:08X}", func_addr, *cut - 4);
      }
    }
    if (cut) {
      result = DiscoverBlocks(decoded, ctx.GetLimits(), func_addr, *region, known_functions,
                              *cut - func_addr, &ctx.GetConfig().switch_tables);
    }
  }

  if (result.blocks.empty()) {
    REXCG_WARN("Analyze: no blocks found for function 0x{:08X}", func_addr);
    return;
  }

  node->Discover(std::move(result.blocks), std::move(result.instructions),
                 std::move(result.labels));
  node->SetFallThroughs(std::move(result.fall_throughs));

  for (const auto& jt : result.jump_tables) {
    graph.AddJumpTableToFunction(func_addr, jt);
  }

  for (u32 target : result.external_calls) {
    if (!graph.IsEntryPoint(target) && !graph.IsImport(target)) {
      if (binary.IsInImportExportRange(target)) {
        continue;
      }
      graph.AddFunction(target, 4, FunctionAuthority::kDiscovered, true);
    }
  }

  for (u32 target : result.tail_calls) {
    if (result.fall_throughs.contains(target)) {
      continue;
    }
    if (CanRegisterTailTarget(ctx, target) && graph.GetFunctionContaining(target) == nullptr) {
      REXCG_TRACE("Discover: registering external tail-branch target 0x{:08X} from sub_{:08X}",
                  target, func_addr);
      graph.AddFunction(target, 4, FunctionAuthority::kDiscovered, true);
    }
  }

  for (const auto& branch : result.unresolved_jumps) {
    graph.AddUnresolvedJumpToFunction(func_addr, branch.site, branch.target, branch.is_call,
                                      branch.is_conditional);
  }

  if (pdata_size > 0) {
    std::unordered_set<u32> discovered_addrs;
    for (const auto& block : node->GetBlocks()) {
      for (u32 addr = block.base; addr < block.base + block.size; addr += 4) {
        discovered_addrs.insert(addr);
      }
    }

    u32 pdata_end = func_addr + pdata_size;
    const u8* func_data = binary.Translate(func_addr);
    if (func_data) {
      for (u32 offset = 0; offset < pdata_size; offset += 4) {
        u32 site = func_addr + offset;

        if (discovered_addrs.count(site))
          continue;

        auto invalid_it = ctx.GetAnalysisState().invalid_instructions.find(site);
        if (invalid_it != ctx.GetAnalysisState().invalid_instructions.end()) {
          continue;
        }

        u32 insn = memory::load<be_u32>(func_data + offset);
        u32 opcode = PPC_OP(insn);

        if (opcode != PPC_OP_B && opcode != PPC_OP_BC)
          continue;

        u32 target = 0;
        bool is_call = PPC_BL(insn);
        bool is_absolute = PPC_BA(insn);

        if (opcode == PPC_OP_B) {
          i32 branch_offset = PPC_BI(insn);
          target = is_absolute ? static_cast<u32>(branch_offset) : site + branch_offset;
        } else {
          i32 branch_offset = PPC_BD(insn);
          target = is_absolute ? static_cast<u32>(branch_offset) : site + branch_offset;
        }

        if (!is_call && target >= func_addr && target < pdata_end) {
          continue;
        }

        graph.AddUnresolvedJumpToFunction(func_addr, site, target, is_call, false);

        if (is_call && !graph.IsEntryPoint(target) && !graph.IsImport(target)) {
          if (binary.IsInImportExportRange(target)) {
            continue;
          }
          graph.AddFunction(target, 4, FunctionAuthority::kDiscovered, true);
        }
      }
    }
  }
}

/**
 * Registers branch thunks that only a data pointer reaches: a word in a data section points at a
 * lone unconditional `b` to a known function entry, and the word before the stub is padding or an
 * unconditional terminator, so nothing falls into it. No direct branch names such a stub, so
 * without an entry an indirect call through the pointer has no function to land on.
 *
 * @return The number of stubs registered.
 */
size_t RegisterDataReferencedThunks(CodegenContext& ctx) {
  using rex::codegen::detail::Opcode;
  auto& graph = ctx.graph;
  const auto& binary = ctx.GetBinary();
  const auto& decoded = ctx.GetDecoded();

  size_t registered = 0;
  for (const auto& section : binary.GetSections()) {
    if (section.executable || !section.data)
      continue;
    for (u32 offset = 0; offset + 4 <= section.size; offset += 4) {
      const u32 stub = memory::load<be_u32>(section.data + offset);
      if ((stub & 3) != 0 || !binary.IsExecutable(stub) || graph.IsEntryPoint(stub) ||
          binary.IsInImportExportRange(stub))
        continue;
      const auto* insn = decoded.FindInsn(stub);
      if (!insn || insn->opcode != Opcode::b || !insn->branch_target ||
          *insn->branch_target == stub || !graph.IsEntryPoint(*insn->branch_target))
        continue;
      const auto* prev = decoded.FindInsn(stub - 4);
      if (prev && !IsInvalid(*prev) && !(prev->IsBranchAlways() && !prev->IsCall()) &&
          !prev->IsTrapAlways())
        continue;
      REXCG_TRACE("Discover: registering data-referenced thunk 0x{:08X} -> 0x{:08X}", stub,
                  *insn->branch_target);
      graph.AddFunction(stub, 4, FunctionAuthority::kDiscovered, true);
      ++registered;
    }
  }
  return registered;
}

void DiscoverAllFunctions(CodegenContext& ctx) {
  REXCG_TRACE("Analyze: starting iterative discovery...");

  auto& graph = ctx.graph;
  auto& binary = ctx.GetBinary();

  if (size_t thunks = RegisterDataReferencedThunks(ctx)) {
    REXCG_DEBUG("Analyze: registered {} data-referenced branch thunks", thunks);
  }

  size_t iteration = 0;
  size_t last_function_count = 0;
  const size_t max_iterations = ctx.GetLimits().max_discovery_iterations;

  while (iteration < max_iterations) {
    iteration++;

    size_t current_function_count = graph.GetFunctionCount();
    if (current_function_count == last_function_count && iteration > 1) {
      REXCG_DEBUG("Analyze: fixed point at iteration {} ({} functions)", iteration,
                  current_function_count);
      break;
    }

    last_function_count = current_function_count;

    auto known_functions = BuildKnownFunctions(graph);
    if (DiscoverPendingFunctions(ctx, known_functions) == 0) {
      break;
    }
  }

  REXCG_TRACE("Analyze: {} functions after call graph expansion", graph.GetFunctionCount());

  {
    VTableScanner vt_scanner(binary);
    auto vtables = vt_scanner.Scan();

    size_t new_functions = 0;

    for (const auto& vt : vtables) {
      for (u32 func_addr : vt.slots) {
        if (graph.IsEntryPoint(func_addr))
          continue;
        if (binary.IsInImportExportRange(func_addr))
          continue;

        graph.AddFunction(func_addr, 4, FunctionAuthority::kVTable, true);
        new_functions++;
      }
    }

    REXCG_TRACE("Analyze: VTable scan found {} vtables, {} new functions", vtables.size(),
                new_functions);

    if (new_functions > 0) {
      size_t vtable_iteration = 0;
      const size_t max_vtable_iterations = ctx.GetLimits().max_vtable_iterations;

      while (vtable_iteration < max_vtable_iterations) {
        vtable_iteration++;

        auto known_functions = BuildKnownFunctions(graph);
        if (DiscoverPendingFunctions(ctx, known_functions) == 0)
          break;

        if (graph.GetFunctionCount() == last_function_count)
          break;
        last_function_count = graph.GetFunctionCount();
      }
    }
  }

  REXCG_TRACE("Analyze: {} total functions after vtable scan", graph.GetFunctionCount());

  // Final pass: register any remaining unresolved unconditional tail-branch targets that do not
  // fall inside an existing function's discovered blocks (for example, an assembly target reached
  // only via `b target` or an unvisited trailing thunk).
  for (size_t tail_iter = 0; tail_iter < max_iterations; ++tail_iter) {
    auto block_index = BuildDiscoveredBlockIndex(graph);
    std::vector<u32> new_targets;
    std::unordered_set<u32> seen;
    for (const auto& [base, node] : graph.GetFunctions()) {
      for (const auto& jump : node->GetUnresolvedJumps()) {
        if (jump.is_call || jump.is_conditional) {
          continue;
        }
        if (seen.insert(jump.target).second && CanRegisterTailTarget(ctx, jump.target) &&
            !IsInsideBlockIndex(block_index, jump.target)) {
          new_targets.push_back(jump.target);
        }
      }
    }
    if (new_targets.empty()) {
      break;
    }
    for (u32 target : new_targets) {
      REXCG_TRACE("Analyze: registering unresolved tail-branch target 0x{:08X}", target);
      graph.AddFunction(target, 4, FunctionAuthority::kDiscovered, true);
    }
    auto known_functions = BuildKnownFunctions(graph);
    if (DiscoverPendingFunctions(ctx, known_functions) == 0) {
      break;
    }
  }
}

}  // anonymous namespace

size_t DiscoverPendingFunctions(CodegenContext& ctx,
                                const std::unordered_set<u32>& known_functions,
                                std::vector<u32>* discovered_out) {
  std::vector<u32> pending = ctx.graph.TakeDiscoverableFunctions();
  for (u32 func_addr : pending) {
    DiscoverFunction(ctx, func_addr, known_functions);
    if (discovered_out) {
      discovered_out->push_back(func_addr);
    }
  }
  return pending.size();
}

namespace detail {

[[nodiscard]] Result<void> DiscoverFunctions(CodegenContext& ctx, IProgressReporter* reporter) {
  (void)reporter;
  DiscoverAllFunctions(ctx);
  return Ok();
}

}  // namespace detail

}  // namespace rex::codegen
