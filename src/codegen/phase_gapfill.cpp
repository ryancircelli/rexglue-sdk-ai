/**
 * @file        codegen/phase_gapfill.cpp
 * @brief       GapFill phase that finds uncovered code regions and registers them as functions
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "decoded_binary.h"
#include "parallel.h"
#include "ppc/disasm.h"
#include "ppc/instruction.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "pipeline.h"
#include "known_function.h"

#include <rex/logging/log_category.h>
#include "codegen_categories.h"

#include <rex/memory/endian.h>

#include <ppc.h>

using rex::codegen::detail::DecodeInstruction;
using rex::codegen::detail::Disassemble;
using rex::codegen::detail::Opcode;

namespace rex::codegen {

namespace {

struct RDataRange {
  u32 start = 0;
  u32 end = 0;
  bool valid = false;
};

RDataRange FindRDataRange(const BinaryView& binary) {
  const auto* rdata_section = binary.FindSectionByName(".rdata");
  if (!rdata_section) {
    return {};
  }
  return {rdata_section->base_address, rdata_section->base_address + rdata_section->size, true};
}

/**
 * Reports whether an address holds exception handler data, a known entry point at +0 followed by
 * a pointer into .rdata at +4.
 *
 * @param graph Function graph holding the known entry points.
 */
bool IsExceptionData(const BinaryView& binary, const FunctionGraph& graph, const RDataRange& rdata,
                     u32 addr) {
  if (!rdata.valid) {
    return false;
  }
  const u8* data = binary.Translate(addr);
  if (!data) {
    return false;
  }

  const u32 second_dword = memory::load<be_u32>(data + 4);
  if (second_dword < rdata.start || second_dword >= rdata.end) {
    return false;
  }

  const u32 first_dword = memory::load<be_u32>(data);
  if (!graph.IsEntryPoint(first_dword)) {
    return false;
  }

  REXCG_TRACE(
      "GapFill: 0x{:08X} looks like exception data (handler=0x{:08X}, scope=0x{:08X}), skipping",
      addr, first_dword, second_dword);
  return true;
}

/** Disjoint address ranges covered by functions. */
class Coverage {
 public:
  void Add(u32 start, u32 end) {
    if (end <= start)
      return;
    auto it = ranges_->upper_bound(start);
    if (it != ranges_->begin()) {
      auto prev = std::prev(it);
      if (prev->second >= start) {
        start = prev->first;
        end = std::max(end, prev->second);
        it = ranges_->erase(prev);
      }
    }
    while (it != ranges_->end() && it->first <= end) {
      end = std::max(end, it->second);
      it = ranges_->erase(it);
    }
    (*ranges_)[start] = end;
  }

  /**
   * Finds the end of the range that holds an address.
   *
   * @return The address 1 past the range, or 0 when none holds the address.
   */
  u32 GetCoveredEnd(u32 addr) const {
    auto it = ranges_->upper_bound(addr);
    if (it == ranges_->begin())
      return 0;
    --it;
    return addr < it->second ? it->second : 0;
  }

 private:
  std::unique_ptr<std::map<u32, u32>> ranges_ = std::make_unique<std::map<u32, u32>>();
};

/**
 * Reports whether an instruction reads a nonvolatile register before anything wrote it, or writes
 * one before saving it. A store through r1 only saves.
 *
 * @param code The big endian instruction word.
 * @return True when the word cannot start a function.
 */
bool HasNonvolatileFirst(const u8* code) {
  constexpr u32 kFirstNonvolatile = 14;
  constexpr u32 kStackPointer = 1;
  constexpr std::array<std::string_view, 6> kSourceFirst = {"st", "cmp", "mt", "tw", "td", "dcb"};

  ppc_insn insn;
  if (Disassemble(code, 0, insn) <= 0 || insn.opcode == nullptr)
    return false;

  const std::string_view name = insn.opcode->name;
  std::array<u32, 8> regs{};
  size_t reg_count = 0;
  const std::string_view operands = insn.op_str;
  for (size_t i = 0; i + 1 < operands.size(); ++i) {
    const bool starts_token =
        i == 0 || !std::isalnum(static_cast<unsigned char>(operands[i - 1]));
    if (operands[i] != 'r' || !starts_token ||
        !std::isdigit(static_cast<unsigned char>(operands[i + 1])))
      continue;
    u32 reg = 0;
    for (++i; i < operands.size() && std::isdigit(static_cast<unsigned char>(operands[i])); ++i)
      reg = reg * 10 + static_cast<u32>(operands[i] - '0');
    if (reg_count < regs.size()) {
      regs[reg_count++] = reg;
    }
    --i;
  }

  size_t start = 0;
  const bool is_store = name.starts_with("st");
  const bool writes_first =
      std::none_of(kSourceFirst.begin(), kSourceFirst.end(),
                   [&](std::string_view prefix) { return name.starts_with(prefix); });
  if (writes_first && start < reg_count) {
    if (regs[start] >= kFirstNonvolatile)
      return true;
    ++start;
  }
  if (is_store && reg_count - start > 1 && regs[start + 1] == kStackPointer) {
    start += 2;
  }

  for (size_t i = start; i < reg_count; ++i) {
    if (regs[i] >= kFirstNonvolatile)
      return true;
  }
  return false;
}

constexpr u8 kWordReachesTerm = 1u << 0;
constexpr u8 kWordIsTerm = 1u << 1;
constexpr u8 kWordNonvolatileFirst = 1u << 2;

bool IsGapFillTerminator(const DecodedInsn& insn) {
  return insn.IsReturn() || insn.opcode == Opcode::bcctr || insn.opcode == Opcode::b ||
         insn.opcode == Opcode::ba || insn.IsTrapAlways();
}

bool HasUncoveredAddress(const CodeRegion& region, const Coverage& coverage) {
  u32 addr = region.start;
  while (addr < region.end) {
    const u32 end = coverage.GetCoveredEnd(addr);
    if (end == 0) {
      return true;
    }
    addr = end;
  }
  return false;
}

void ComputeRegionTerminatorFlags(const BinaryView& binary, const DecodedBinary& decoded,
                                  const CodeRegion& region, std::vector<u8>& flags) {
  const size_t word_count = (region.end - region.start + 3) / 4;
  flags.assign(word_count, 0);

  bool reaches = false;
  for (size_t i = word_count; i-- > 0;) {
    const u32 cursor = region.start + static_cast<u32>(i * 4);
    const DecodedInsn* predecoded = decoded.FindInsn(cursor);
    DecodedInsn fallback{};
    const DecodedInsn* insn = predecoded;
    if (!insn) {
      const u8* data = binary.Translate(cursor);
      if (!data) {
        reaches = false;
        continue;
      }
      fallback = DecodeInstruction(cursor, memory::load<be_u32>(data));
      insn = &fallback;
    }

    if (insn->opcode == Opcode::kUnknown) {
      reaches = false;
      continue;
    }
    if (IsGapFillTerminator(*insn)) {
      reaches = true;
      flags[i] = kWordReachesTerm | kWordIsTerm;
    } else if (reaches) {
      flags[i] = kWordReachesTerm;
    }
  }
}

void ComputeRegionNonvolatileFlags(const BinaryView& binary, const CodeRegion& region,
                                   const Coverage& coverage, std::vector<u8>& flags,
                                   size_t word_begin, size_t word_end) {
  u32 addr = region.start + static_cast<u32>(word_begin * 4);
  const u32 limit =
      std::min(region.end, region.start + static_cast<u32>(word_end * 4));
  while (addr < limit) {
    if (const u32 covered_end = coverage.GetCoveredEnd(addr)) {
      addr = covered_end;
      continue;
    }
    const size_t idx = (addr - region.start) / 4;
    if ((flags[idx] & kWordReachesTerm) != 0) {
      const u8* word_ptr = binary.Translate(addr);
      if (!word_ptr || HasNonvolatileFirst(word_ptr)) {
        flags[idx] |= kWordNonvolatileFirst;
      }
    }
    addr += 4;
  }
}

/**
 * Reports whether an uncovered word is data rather than the start of a function using the
 * precomputed per-region terminator and nonvolatile flags plus live coverage and graph state.
 */
bool IsDataWordCached(const BinaryView& binary, const FunctionGraph& graph,
                      const RDataRange& rdata, const CodeRegion& region,
                      const std::vector<u8>& flags, const Coverage& coverage, u32 addr) {
  const size_t idx = (addr - region.start) / 4;
  const u8 word_flags = flags[idx];
  if ((word_flags & kWordReachesTerm) == 0) {
    return true;
  }
  if ((word_flags & kWordNonvolatileFirst) != 0) {
    return true;
  }
  if (IsExceptionData(binary, graph, rdata, addr)) {
    return true;
  }
  // A single word that falls straight into known code is a stray literal, not a function.
  if ((word_flags & kWordIsTerm) == 0 && addr + 4 < region.end &&
      coverage.GetCoveredEnd(addr + 4)) {
    return true;
  }
  return false;
}

Coverage BuildCoverage(const FunctionGraph& graph) {
  Coverage coverage;
  for (const auto& [addr, node] : graph.GetFunctions()) {
    coverage.Add(addr, addr + node->GetSize());
  }
  return coverage;
}

void DiscoverRegisteredFunctions(CodegenContext& ctx, std::unordered_set<u32>& known,
                                 Coverage& coverage) {
  auto& graph = ctx.graph;
  const size_t max_iterations = ctx.GetLimits().max_discovery_iterations;
  std::vector<u32> discovered;
  for (size_t iteration = 0; iteration < max_iterations; ++iteration) {
    const size_t count = graph.GetFunctionCount();
    discovered.clear();
    const size_t attempted = DiscoverPendingFunctions(ctx, known, &discovered);
    for (u32 addr : discovered) {
      if (const auto* node = graph.GetFunction(addr)) {
        coverage.Add(addr, addr + node->GetSize());
      }
    }
    if (attempted == 0 || graph.GetFunctionCount() == count) {
      break;
    }
    for (u32 added : graph.PeekDiscoverableFunctions()) {
      if (const auto* node = graph.GetFunction(added)) {
        if (node->GetAuthority() != FunctionAuthority::kHelper) {
          known.insert(added);
        }
      }
    }
  }
  for (u32 remaining : graph.PeekDiscoverableFunctions()) {
    if (const auto* node = graph.GetFunction(remaining)) {
      coverage.Add(remaining, remaining + node->GetSize());
    }
  }
}

void GapFillCodeRegions(CodegenContext& ctx) {
  REXCG_TRACE("Analyze: checking for uncovered code regions...");

  auto& graph = ctx.graph;
  const auto& binary = ctx.GetBinary();
  const auto& decoded = ctx.GetDecoded();
  const auto& regions = ctx.scan.code_regions;
  const RDataRange rdata = FindRDataRange(binary);

  Coverage coverage = BuildCoverage(graph);
  auto known = BuildKnownFunctions(graph);

  // Precompute per-word terminator reachability and nonvolatile-first checks in parallel across
  // all regions that contain at least one initially uncovered address.
  constexpr size_t kLargeRegionWordThreshold = 16384;
  const u32 jobs = ctx.GetEffectiveJobs();
  std::vector<std::vector<u8>> region_flags(regions.size());

  ParallelForRange(
      regions.size(), jobs,
      [&](size_t begin, size_t end) {
        for (size_t idx = begin; idx < end; ++idx) {
          const auto& region = regions[idx];
          if (!HasUncoveredAddress(region, coverage)) {
            continue;
          }
          auto& flags = region_flags[idx];
          ComputeRegionTerminatorFlags(binary, decoded, region, flags);
          if (flags.size() < kLargeRegionWordThreshold) {
            ComputeRegionNonvolatileFlags(binary, region, coverage, flags, 0, flags.size());
          }
        }
      },
      32);

  for (size_t idx = 0; idx < regions.size(); ++idx) {
    auto& flags = region_flags[idx];
    if (flags.size() < kLargeRegionWordThreshold) {
      continue;
    }
    const auto& region = regions[idx];
    ParallelForRange(
        flags.size(), jobs,
        [&](size_t begin, size_t end) {
          ComputeRegionNonvolatileFlags(binary, region, coverage, flags, begin, end);
        },
        1024);
  }

  size_t registered = 0;

  for (size_t idx = 0; idx < regions.size(); ++idx) {
    const auto& flags = region_flags[idx];
    if (flags.empty()) {
      continue;
    }
    const auto& region = regions[idx];
    u32 addr = region.start;
    while (addr < region.end) {
      if (u32 end = coverage.GetCoveredEnd(addr)) {
        addr = end;
        continue;
      }
      if (IsDataWordCached(binary, graph, rdata, region, flags, coverage, addr)) {
        addr += 4;
        continue;
      }

      graph.AddFunction(addr, 4, FunctionAuthority::kGapFill, false);
      known.insert(addr);
      DiscoverRegisteredFunctions(ctx, known, coverage);
      REXCG_TRACE("GapFill: registered sub_{:08X}", addr);
      ++registered;

      addr = std::max(addr + 4, coverage.GetCoveredEnd(addr));
    }
  }

  REXCG_TRACE("Analyze: registered {} GAP_FILL functions", registered);
}

void CleanupAbsorbedGapFills(CodegenContext& ctx) {
  auto& graph = ctx.graph;

  std::vector<std::pair<u32, u32>> absorbing;
  absorbing.reserve(graph.GetFunctionCount());
  std::vector<u32> gap_fills;

  for (const auto& [addr, node] : graph.GetFunctions()) {
    const bool is_gap_fill = node->GetAuthority() == FunctionAuthority::kGapFill;
    if (is_gap_fill) {
      gap_fills.push_back(addr);
    }

    const u32 base = node->GetBase();
    const u32 end = node->GetEnd();
    if (end <= base || (is_gap_fill && base == std::numeric_limits<u32>::max())) {
      continue;
    }
    const u32 min_absorbed = is_gap_fill ? (base + 1) : base;
    if (min_absorbed >= end) {
      continue;
    }

    const auto& blocks = node->GetBlocks();
    const auto auth = node->GetAuthority();
    if (blocks.empty() || auth == FunctionAuthority::kConfig || auth == FunctionAuthority::kPData) {
      absorbing.emplace_back(min_absorbed, end);
    } else {
      for (const auto& block : blocks) {
        const u32 b_start = std::max(block.base, min_absorbed);
        const u32 b_end = std::min(block.GetEnd(), end);
        if (b_start < b_end) {
          absorbing.emplace_back(b_start, b_end);
        }
      }
    }
  }

  if (gap_fills.empty() || absorbing.empty()) {
    return;
  }

  std::sort(absorbing.begin(), absorbing.end());
  size_t merged = 0;
  for (size_t i = 1; i < absorbing.size(); ++i) {
    if (absorbing[i].first <= absorbing[merged].second) {
      absorbing[merged].second = std::max(absorbing[merged].second, absorbing[i].second);
    } else {
      absorbing[++merged] = absorbing[i];
    }
  }
  absorbing.resize(merged + 1);

  std::vector<u32> to_remove;
  for (u32 addr : gap_fills) {
    auto it = std::upper_bound(absorbing.begin(), absorbing.end(), addr,
                               [](u32 a, const std::pair<u32, u32>& r) { return a < r.first; });
    if (it != absorbing.begin() && addr < std::prev(it)->second) {
      to_remove.push_back(addr);
    }
  }

  for (u32 addr : to_remove) {
    graph.RemoveFunction(addr);
  }

  if (!to_remove.empty()) {
    REXCG_TRACE("Analyze: removed {} absorbed GAP_FILL functions", to_remove.size());
  }
}

}  // anonymous namespace

namespace detail {

[[nodiscard]] Result<void> GapFill(CodegenContext& ctx, IProgressReporter* reporter) {
  (void)reporter;
  GapFillCodeRegions(ctx);
  CleanupAbsorbedGapFills(ctx);

  return Ok();
}

}  // namespace detail

}  // namespace rex::codegen
