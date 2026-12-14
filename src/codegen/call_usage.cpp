#include "call_usage.h"

#include <algorithm>
#include <deque>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "parallel.h"
#include "ppc/instruction.h"

namespace rex::codegen {

namespace {

using rex::codegen::detail::Instruction;
using rex::codegen::detail::Opcode;
using rex::codegen::detail::RegisterEffects;

constexpr u32 kFirstArgumentGPR = 3;
constexpr u32 kGPRArgumentCount = 8;
constexpr u32 kFirstArgumentFPR = 1;
constexpr u32 kFPRArgumentCount = 13;
constexpr size_t kExit = ~static_cast<size_t>(0);

struct Live {
  u32 gpr = 0;
  u32 fpr = 0;

  bool operator==(const Live&) const = default;
};

struct Node {
  const Instruction* instruction = nullptr;
  RegisterEffects effects;
  std::vector<size_t> successors;
};

bool IsCallOutOfFunction(const FunctionNode& fn, const Instruction& instruction) {
  if (!instruction.IsCall()) {
    return false;
  }
  return !instruction.branch_target.has_value() || !fn.IsWithinBounds(*instruction.branch_target);
}

std::optional<u32> GetDirectTarget(const FunctionNode& fn, const Instruction& instruction,
                                   const std::unordered_set<u32>& millicode) {
  switch (instruction.opcode) {
    case Opcode::b:
    case Opcode::ba:
    case Opcode::bl:
    case Opcode::bla:
    case Opcode::bc:
    case Opcode::bca:
    case Opcode::bcl:
    case Opcode::bcla:
      break;
    default:
      return std::nullopt;
  }
  if (!instruction.branch_target || fn.IsWithinBounds(*instruction.branch_target) ||
      millicode.contains(*instruction.branch_target)) {
    return std::nullopt;
  }
  return instruction.branch_target;
}

std::vector<Node> BuildNodes(const FunctionNode& fn, const std::unordered_set<u32>& millicode,
                             const std::unordered_map<u32, CallUsage>& callees) {
  std::vector<const Instruction*> sorted(fn.GetInstructions().begin(), fn.GetInstructions().end());
  std::ranges::sort(sorted, {}, &Instruction::address);

  std::vector<Node> nodes(sorted.size());
  std::unordered_map<u32, size_t> index_of;
  for (size_t i = 0; i < sorted.size(); ++i) {
    nodes[i].instruction = sorted[i];
    index_of.emplace(sorted[i]->address, i);
  }
  const auto find = [&](u32 address) {
    const auto it = index_of.find(address);
    return it == index_of.end() ? kExit : it->second;
  };

  u32 frame_address = ~0u;
  for (const Node& node : nodes) {
    if (detail::IsFrameAllocation(*node.instruction)) {
      frame_address = node.instruction->address;
      break;
    }
  }

  for (size_t i = 0; i < nodes.size(); ++i) {
    const Instruction& instruction = *nodes[i].instruction;
    Node& node = nodes[i];
    const bool internal_call = instruction.IsCall() && !IsCallOutOfFunction(fn, instruction);
    const bool millicode_call = instruction.IsCall() && instruction.branch_target.has_value() &&
                                millicode.contains(*instruction.branch_target);
    if (!internal_call && !millicode_call) {
      node.effects = detail::GetRegisterEffects(instruction);
    }
    if (instruction.address < frame_address && detail::IsCallerFrameSpill(instruction)) {
      node.effects = {};
    }
    if (const auto target = GetDirectTarget(fn, instruction, millicode)) {
      if (const auto callee = callees.find(*target); callee != callees.end()) {
        node.effects.gpr_use |= static_cast<u32>(callee->second.gpr_mask) << kFirstArgumentGPR;
        node.effects.fpr_use |= static_cast<u32>(callee->second.fpr_mask) << kFirstArgumentFPR;
      }
    }

    const size_t next = find(instruction.address + 4);
    switch (instruction.opcode) {
      case Opcode::b:
      case Opcode::ba:
        node.successors.push_back(instruction.branch_target ? find(*instruction.branch_target)
                                                            : kExit);
        break;
      case Opcode::bc:
      case Opcode::bca:
        node.successors.push_back(instruction.branch_target ? find(*instruction.branch_target)
                                                            : kExit);
        if (!instruction.IsBranchAlways()) {
          node.successors.push_back(next);
        }
        break;
      case Opcode::bclr:
        node.successors.push_back(kExit);
        if (instruction.IsConditional()) {
          node.successors.push_back(next);
        }
        break;
      case Opcode::bcctr: {
        const auto& tables = fn.GetJumpTables();
        const auto table = std::ranges::find(tables, instruction.address, &JumpTable::bctr_address);
        if (table != tables.end() && !table->targets.empty()) {
          for (const u32 target : table->targets) {
            node.successors.push_back(find(target));
          }
        } else {
          node.successors.push_back(kExit);
        }
        if (instruction.IsConditional()) {
          node.successors.push_back(next);
        }
        break;
      }
      default:
        node.successors.push_back(next);
        if (internal_call && instruction.branch_target) {
          node.successors.push_back(find(*instruction.branch_target));
        }
        break;
    }
  }
  return nodes;
}

struct CompiledNode {
  RegisterEffects effects;
  size_t callee_index = kExit;
  size_t succ0 = kExit;
  size_t succ1 = kExit;
  u32 extra_succ_begin = 0;
  u32 extra_succ_count = 0;
};

struct CompiledFunction {
  std::vector<CompiledNode> nodes;
  std::vector<size_t> extra_successors;
  std::vector<size_t> callees;
  size_t entry_index = kExit;
};

CompiledFunction CompileFunction(const FunctionNode& fn, const std::unordered_set<u32>& millicode,
                                 const std::unordered_map<u32, size_t>& index_of,
                                 std::vector<const Instruction*>& sorted) {
  CompiledFunction compiled;
  if (fn.GetInstructions().empty()) {
    return compiled;
  }

  sorted.assign(fn.GetInstructions().begin(), fn.GetInstructions().end());
  std::ranges::sort(sorted, {}, &Instruction::address);

  const size_t n = sorted.size();
  compiled.nodes.resize(n);

  const auto find_node = [&](u32 address) -> size_t {
    const auto it = std::ranges::lower_bound(sorted, address, {}, &Instruction::address);
    if (it != sorted.end() && (*it)->address == address) {
      return static_cast<size_t>(it - sorted.begin());
    }
    return kExit;
  };
  compiled.entry_index = find_node(fn.GetBase());

  u32 frame_address = ~0u;
  for (const Instruction* insn : sorted) {
    if (detail::IsFrameAllocation(*insn)) {
      frame_address = insn->address;
      break;
    }
  }

  auto add_succ = [&](CompiledNode& node, size_t target) {
    if (target == kExit) {
      return;
    }
    if (node.succ0 == kExit) {
      node.succ0 = target;
    } else if (node.succ1 == kExit) {
      node.succ1 = target;
    } else {
      if (node.extra_succ_count == 0) {
        node.extra_succ_begin = static_cast<u32>(compiled.extra_successors.size());
      }
      compiled.extra_successors.push_back(target);
      ++node.extra_succ_count;
    }
  };

  for (size_t i = 0; i < n; ++i) {
    const Instruction& instruction = *sorted[i];
    CompiledNode& node = compiled.nodes[i];
    const bool internal_call = instruction.IsCall() && !IsCallOutOfFunction(fn, instruction);
    const bool millicode_call = instruction.IsCall() && instruction.branch_target.has_value() &&
                                millicode.contains(*instruction.branch_target);
    if (!internal_call && !millicode_call) {
      node.effects = detail::GetRegisterEffects(instruction);
    }
    if (instruction.address < frame_address && detail::IsCallerFrameSpill(instruction)) {
      node.effects = {};
    }
    if (const auto target = GetDirectTarget(fn, instruction, millicode)) {
      if (const auto callee = index_of.find(*target); callee != index_of.end()) {
        node.callee_index = callee->second;
        compiled.callees.push_back(callee->second);
      }
    }

    const size_t next =
        (i + 1 < n && sorted[i + 1]->address == instruction.address + 4) ? (i + 1) : kExit;
    switch (instruction.opcode) {
      case Opcode::b:
      case Opcode::ba:
        if (instruction.branch_target) {
          add_succ(node, find_node(*instruction.branch_target));
        }
        break;
      case Opcode::bc:
      case Opcode::bca:
        if (instruction.branch_target) {
          add_succ(node, find_node(*instruction.branch_target));
        }
        if (!instruction.IsBranchAlways()) {
          add_succ(node, next);
        }
        break;
      case Opcode::bclr:
        if (instruction.IsConditional()) {
          add_succ(node, next);
        }
        break;
      case Opcode::bcctr: {
        const auto& tables = fn.GetJumpTables();
        const auto table = std::ranges::find(tables, instruction.address, &JumpTable::bctr_address);
        if (table != tables.end() && !table->targets.empty()) {
          for (const u32 target : table->targets) {
            add_succ(node, find_node(target));
          }
        }
        if (instruction.IsConditional()) {
          add_succ(node, next);
        }
        break;
      }
      default:
        add_succ(node, next);
        if (internal_call && instruction.branch_target) {
          add_succ(node, find_node(*instruction.branch_target));
        }
        break;
    }
  }

  if (compiled.callees.size() > 1) {
    std::ranges::sort(compiled.callees);
    const auto dup = std::ranges::unique(compiled.callees);
    compiled.callees.erase(dup.begin(), dup.end());
  }
  return compiled;
}

CallUsage EvaluateCompiled(const CompiledFunction& fn, std::span<const CallUsage> usages,
                           std::vector<Live>& live_in) {
  if (fn.entry_index == kExit) {
    return {};
  }
  live_in.assign(fn.nodes.size(), Live{});

  bool changed = true;
  while (changed) {
    changed = false;
    for (size_t i = fn.nodes.size(); i-- > 0;) {
      const CompiledNode& node = fn.nodes[i];
      Live out;
      if (node.succ0 != kExit) {
        out.gpr |= live_in[node.succ0].gpr;
        out.fpr |= live_in[node.succ0].fpr;
      }
      if (node.succ1 != kExit) {
        out.gpr |= live_in[node.succ1].gpr;
        out.fpr |= live_in[node.succ1].fpr;
      }
      for (u32 k = 0; k < node.extra_succ_count; ++k) {
        const size_t successor = fn.extra_successors[node.extra_succ_begin + k];
        out.gpr |= live_in[successor].gpr;
        out.fpr |= live_in[successor].fpr;
      }
      u32 gpr_use = node.effects.gpr_use;
      u32 fpr_use = node.effects.fpr_use;
      if (node.callee_index != kExit) {
        const CallUsage& callee = usages[node.callee_index];
        gpr_use |= static_cast<u32>(callee.gpr_mask) << kFirstArgumentGPR;
        fpr_use |= static_cast<u32>(callee.fpr_mask) << kFirstArgumentFPR;
      }
      const Live in{gpr_use | (out.gpr & ~node.effects.gpr_def),
                    fpr_use | (out.fpr & ~node.effects.fpr_def)};
      if (in != live_in[i]) {
        live_in[i] = in;
        changed = true;
      }
    }
  }

  const Live& at_entry = live_in[fn.entry_index];
  CallUsage usage;
  usage.gpr_mask =
      static_cast<u8>((at_entry.gpr >> kFirstArgumentGPR) & ((1u << kGPRArgumentCount) - 1));
  usage.fpr_mask =
      static_cast<u16>((at_entry.fpr >> kFirstArgumentFPR) & ((1u << kFPRArgumentCount) - 1));
  return usage;
}

}  // namespace

CallUsage ComputeCallUsage(const FunctionNode& fn, const std::unordered_set<u32>& millicode,
                           const std::unordered_map<u32, CallUsage>& callees) {
  if (fn.GetInstructions().empty()) {
    return {};
  }
  const std::vector<Node> nodes = BuildNodes(fn, millicode, callees);
  std::vector<Live> live_in(nodes.size());

  bool changed = true;
  while (changed) {
    changed = false;
    for (size_t i = nodes.size(); i-- > 0;) {
      Live out;
      for (const size_t successor : nodes[i].successors) {
        if (successor != kExit) {
          out.gpr |= live_in[successor].gpr;
          out.fpr |= live_in[successor].fpr;
        }
      }
      const RegisterEffects& effects = nodes[i].effects;
      const Live in{effects.gpr_use | (out.gpr & ~effects.gpr_def),
                    effects.fpr_use | (out.fpr & ~effects.fpr_def)};
      if (in != live_in[i]) {
        live_in[i] = in;
        changed = true;
      }
    }
  }

  const auto entry = std::ranges::find(nodes, fn.GetBase(),
                                       [](const Node& node) { return node.instruction->address; });
  if (entry == nodes.end()) {
    return {};
  }
  const Live& at_entry = live_in[static_cast<size_t>(entry - nodes.begin())];
  CallUsage usage;
  usage.gpr_mask =
      static_cast<u8>((at_entry.gpr >> kFirstArgumentGPR) & ((1u << kGPRArgumentCount) - 1));
  usage.fpr_mask =
      static_cast<u16>((at_entry.fpr >> kFirstArgumentFPR) & ((1u << kFPRArgumentCount) - 1));
  return usage;
}

std::unordered_map<u32, CallUsage> ComputeCallUsages(std::span<const FunctionNode* const> functions,
                                                     const std::unordered_set<u32>& millicode,
                                                     u32 jobs) {
  std::unordered_map<u32, size_t> index_of;
  index_of.reserve(functions.size());
  for (size_t i = 0; i < functions.size(); ++i) {
    index_of.emplace(functions[i]->GetBase(), i);
  }

  std::vector<CompiledFunction> compiled(functions.size());
  ParallelForRange(
      functions.size(), jobs,
      [&](size_t begin, size_t end) {
        std::vector<const Instruction*> sorted;
        for (size_t i = begin; i < end; ++i) {
          compiled[i] = CompileFunction(*functions[i], millicode, index_of, sorted);
        }
      },
      64);

  std::vector<std::vector<size_t>> callers(functions.size());
  for (size_t i = 0; i < functions.size(); ++i) {
    for (const size_t callee : compiled[i].callees) {
      callers[callee].push_back(i);
    }
  }

  std::vector<CallUsage> usage_vec(functions.size());
  std::deque<size_t> pending;
  std::vector<bool> queued(functions.size(), true);
  for (size_t i = 0; i < functions.size(); ++i) {
    pending.push_back(i);
  }
  std::vector<Live> live_in;
  while (!pending.empty()) {
    const size_t i = pending.front();
    pending.pop_front();
    queued[i] = false;
    const CallUsage usage = EvaluateCompiled(compiled[i], usage_vec, live_in);
    const CallUsage before = usage_vec[i];
    if (usage.gpr_mask == before.gpr_mask && usage.fpr_mask == before.fpr_mask) {
      continue;
    }
    usage_vec[i] = usage;
    for (const size_t caller : callers[i]) {
      if (!queued[caller]) {
        queued[caller] = true;
        pending.push_back(caller);
      }
    }
  }

  std::unordered_map<u32, CallUsage> usages;
  for (size_t i = 0; i < functions.size(); ++i) {
    if (usage_vec[i].gpr_mask != 0 || usage_vec[i].fpr_mask != 0) {
      usages.emplace(functions[i]->GetBase(), usage_vec[i]);
    }
  }
  return usages;
}

}  // namespace rex::codegen
