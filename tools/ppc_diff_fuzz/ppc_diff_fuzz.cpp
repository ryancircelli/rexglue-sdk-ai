/**
 * @file        tools/ppc_diff_fuzz/ppc_diff_fuzz.cpp
 *
 * @copyright   Copyright (c) 2026 ryancircelli
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// Differential fuzzer: seeded random PowerPC functions run as recompiled C++ (codegen, clang++,
// dlopen) and on the zero-JIT VM (fused and unfused) from the same state; every architected
// difference is minimized to the first diverging unit and reported.
//
//   ppc_diff_fuzz --work DIR [--seed N] [--single N] [--multi N] [--game-single N]
//                 [--game-multi N] [--fp-edge N] [--vmx-edge N] [--loops N]
//                 [--game-fp-edge N] [--game-vmx-edge N] [--game-loops N]
//                 [--jobs N] [--findings FILE]
//   ppc_diff_fuzz --emit-corpus DIR [--seed N] [--corpus-cases N]

// SPDX-License-Identifier: BSD-3-Clause

#include "diff_fuzz_runtime.h"

#include <dlfcn.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include <rex/ppc/vm/vm.h>

#include "codegen/binary_view.h"
#include "codegen/codegen_context.h"
#include "codegen/function_graph.h"
#include "codegen/module_stub.h"
#include "codegen/ppc/disasm.h"
#include "codegen/template_registry.h"
#include "codegen/template_render.h"

extern "C" {
extern const struct powerpc_opcode powerpc_opcodes[];
extern const int powerpc_num_opcodes;
}

namespace fs = std::filesystem;
namespace codegen = rex::codegen;
using namespace ppcfuzz;

namespace {

// ---------------------------------------------------------------------------------------------
// Random numbers and fixed encodings.

struct Rng {
  uint64_t s;
  uint64_t Next() {
    uint64_t z = (s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }
  uint32_t Below(uint32_t n) { return static_cast<uint32_t>(Next() % n); }
  int32_t Range(int32_t lo, int32_t hi) { return lo + static_cast<int32_t>(Below(hi - lo + 1)); }
  bool Chance(uint32_t percent) { return Below(100) < percent; }
};

constexpr uint32_t kBlr = 0x4E800020;
constexpr uint32_t kBlPlaceholder = 0x48000003;  // bla 0, patched to bl helper at layout

uint32_t Li(uint32_t d, int32_t v) {
  return 14u << 26 | d << 21 | (static_cast<uint32_t>(v) & 0xFFFF);
}
uint32_t Addi(uint32_t d, uint32_t a, int32_t v) {
  return 14u << 26 | d << 21 | a << 16 | (static_cast<uint32_t>(v) & 0xFFFF);
}
uint32_t Lis(uint32_t d, uint32_t v) {
  return 15u << 26 | d << 21 | (v & 0xFFFF);
}
uint32_t Ori(uint32_t a, uint32_t s, uint32_t v) {
  return 24u << 26 | s << 21 | a << 16 | (v & 0xFFFF);
}
uint32_t Cmpwi(uint32_t bf, uint32_t a, int32_t v) {
  return 11u << 26 | (bf & 7u) << 23 | a << 16 | (static_cast<uint32_t>(v) & 0xFFFF);
}
uint32_t Lwz(uint32_t d, int32_t disp, uint32_t a) {
  return 32u << 26 | d << 21 | a << 16 | (static_cast<uint32_t>(disp) & 0xFFFF);
}
uint32_t Stw(uint32_t s, int32_t disp, uint32_t a) {
  return 36u << 26 | s << 21 | a << 16 | (static_cast<uint32_t>(disp) & 0xFFFF);
}
uint32_t Lfs(uint32_t d, int32_t disp, uint32_t a) {
  return 48u << 26 | d << 21 | a << 16 | (static_cast<uint32_t>(disp) & 0xFFFF);
}
uint32_t Lfd(uint32_t d, int32_t disp, uint32_t a) {
  return 50u << 26 | d << 21 | a << 16 | (static_cast<uint32_t>(disp) & 0xFFFF);
}
uint32_t Stfs(uint32_t s, int32_t disp, uint32_t a) {
  return 52u << 26 | s << 21 | a << 16 | (static_cast<uint32_t>(disp) & 0xFFFF);
}
uint32_t Add(uint32_t d, uint32_t a, uint32_t b) {
  return 31u << 26 | d << 21 | a << 16 | b << 11 | 266u << 1;
}
uint32_t Xor(uint32_t a, uint32_t s, uint32_t b) {
  return 31u << 26 | s << 21 | a << 16 | b << 11 | 316u << 1;
}
uint32_t Mtspr(uint32_t spr, uint32_t s) {
  return 31u << 26 | s << 21 | (spr & 0x1F) << 16 | (spr >> 5) << 11 | 467u << 1;
}
uint32_t Mtcrf(uint32_t mask, uint32_t s) {
  return 31u << 26 | s << 21 | mask << 12 | 144u << 1;
}
uint32_t Fmr(uint32_t d, uint32_t b) {
  return 63u << 26 | d << 21 | b << 11 | 72u << 1;
}
uint32_t Fcmpu(uint32_t bf, uint32_t a, uint32_t b) {
  return 63u << 26 | (bf & 7u) << 23 | a << 16 | b << 11;
}
uint32_t Mtfsf(uint32_t fm, uint32_t b) {
  return 63u << 26 | (fm & 0xFFu) << 17 | (b & 31u) << 11 | 711u << 1;
}
uint32_t Vaddfp(uint32_t d, uint32_t a, uint32_t b) {
  return 4u << 26 | (d & 31u) << 21 | (a & 31u) << 16 | (b & 31u) << 11 | 10u;
}
uint32_t Bc(uint32_t bo, uint32_t bi, int32_t disp) {
  return 16u << 26 | bo << 21 | bi << 16 | (static_cast<uint32_t>(disp) & 0xFFFC);
}
uint32_t B(int32_t disp) {
  return 18u << 26 | (static_cast<uint32_t>(disp) & 0x03FFFFFC);
}

std::string Disasm(uint32_t word, uint32_t pc = 0) {
  const uint32_t be = std::byteswap(word);
  ppc_insn insn{};
  codegen::detail::Disassemble(&be, pc, insn);
  if (!insn.opcode)
    return std::format(".long 0x{:08X}", word);
  return insn.op_str[0] ? std::format("{} {}", insn.opcode->name, insn.op_str)
                        : std::string(insn.opcode->name);
}

const powerpc_opcode* DecodeEntry(uint32_t word, ppc_insn& insn) {
  const uint32_t be = std::byteswap(word);
  insn = {};
  codegen::detail::DisassembleNoText(&be, 4, 0, insn);
  return insn.opcode;
}

// ---------------------------------------------------------------------------------------------
// Opcode pool: every Xenon table entry the VM lowers, classified by what it touches.

enum class Kind { kReg, kLoad, kStore };

struct Op {
  const powerpc_opcode* entry;
  std::string name;
  Kind kind;
  uint32_t primary;
  bool update;
};

bool StartsWithAny(std::string_view s, std::initializer_list<std::string_view> prefixes) {
  for (auto p : prefixes)
    if (s.starts_with(p))
      return true;
  return false;
}

/** Names the generator never emits as random register ops: control flow, system, sync, SPRs. */
bool Denied(std::string_view n) {
  if (n.starts_with("b") || n.starts_with("t") || n == "sc" || n.starts_with("rfi") ||
      n == "hrfid" || n == "attn")
    return true;
  if (StartsWithAny(
          n,
          {"mtspr",   "mfspr",   "mftb",   "mflr",    "mtlr",   "mtmsr",    "mfmsr",    "mtsr",
           "mfsr",    "mtdcr",   "mfdcr",  "slb",     "dcb",    "icb",      "sync",     "lwsync",
           "ptesync", "hwsync",  "eieio",  "isync",   "mbar",   "msync",    "wait",     "dss",
           "dst",     "lwarx",   "ldarx",  "stwcx",   "stdcx",  "lswi",     "lswx",     "stswi",
           "stswx",   "mfpmr",   "mtpmr",  "mfapidi", "mfdcrx", "mtdcrx",   "ecowx",    "eciwx",
           "mfsprg",  "mtsprg",  "mfdec",  "mtdec",   "mfsrr",  "mtsrr",    "mfdar",    "mfdsisr",
           "mtdar",   "mtdsisr", "mfpvr",  "mfear",   "mtear",  "mfsdr1",   "mtsdr1",   "mfibat",
           "mtibat",  "mfdbat",  "mtdbat", "mfhid",   "mthid",  "mfvrsave", "mtvrsave", "mfmmcr",
           "mtmmcr",  "mfpmc",   "mtpmc",  "mfsiar",  "mfsda",  "mfctrl",   "mtctrl",   "mfummcr",
           "mfupmc",  "mfusiar", "mfppr",  "mtppr"}))
    return true;
  return false;
}

Kind KindOf(std::string_view n) {
  if (n == "li" || n == "lis" || n == "la" || n.starts_with("lvsl") || n.starts_with("lvsr"))
    return Kind::kReg;
  if (n.starts_with("l"))
    return Kind::kLoad;
  if (n.starts_with("st") || n.starts_with("dcbz"))
    return Kind::kStore;
  return Kind::kReg;
}

struct Pool {
  std::vector<Op> ops;
  std::map<std::string, std::vector<size_t>> reg_by_name, mem_by_name;
  std::vector<std::string> reg_names, mem_names;
  std::vector<std::string> unlowered;  // Xenon entries the VM does not lower
  size_t xenon_entries = 0;
  size_t denied = 0;
};

bool MemoryForm(uint32_t primary, std::string_view name) {
  if (primary == 31 || primary == 4)
    return true;  // X forms and VMX128 X forms: RA in bits 16-20, RB in bits 11-15
  if (name == "lq" || name == "stq")
    return false;
  return (primary >= 32 && primary <= 55) || primary == 58 || primary == 62;
}

Pool BuildPool() {
  Pool pool;
  Rng rng{0xC0FFEE};
  std::set<std::string> unlowered;
  for (int i = 0; i < powerpc_num_opcodes; ++i) {
    const powerpc_opcode& e = powerpc_opcodes[i];
    if ((e.flags & codegen::detail::kXenonDialect) == 0)
      continue;
    ++pool.xenon_entries;
    const std::string name = e.name;
    const uint32_t primary = static_cast<uint32_t>(e.opcode >> 26) & 0x3F;
    const Kind kind = KindOf(name);
    if (Denied(name) && !name.starts_with("dcbz")) {
      ++pool.denied;
      continue;
    }
    if (kind != Kind::kReg && !MemoryForm(primary, name)) {
      ++pool.denied;
      continue;
    }
    bool decodes = false, lowers = false;
    for (int t = 0; t < 512 && !lowers; ++t) {
      const uint32_t word = static_cast<uint32_t>(e.opcode | (rng.Next() & ~e.mask));
      ppc_insn insn;
      if (DecodeEntry(word, insn) != &e)
        continue;
      decodes = true;
      lowers = rex::ppc::vm::Vm::CanLower(word);
    }
    if (!decodes)
      continue;  // shadowed by an earlier entry (an extended mnemonic)
    if (!lowers) {
      unlowered.insert(name);
      continue;
    }
    const bool update = kind != Kind::kReg && (name.ends_with("u") || name.ends_with("ux"));
    pool.ops.push_back({&e, name, kind, primary, update});
    auto& by = kind == Kind::kReg ? pool.reg_by_name : pool.mem_by_name;
    by[name].push_back(pool.ops.size() - 1);
  }
  for (const auto& [n, v] : pool.reg_by_name)
    pool.reg_names.push_back(n);
  for (const auto& [n, v] : pool.mem_by_name)
    pool.mem_names.push_back(n);
  // Anything that also has a lowered entry under the same name is covered.
  for (const auto& n : unlowered)
    if (!pool.reg_by_name.contains(n) && !pool.mem_by_name.contains(n))
      pool.unlowered.push_back(n);
  return pool;
}

// ---------------------------------------------------------------------------------------------
// Cases.

struct Unit {
  std::vector<uint32_t> words;
  std::string label;      // core mnemonic, or skip/loop/call/prologue
  uint32_t core = 0;      // the word under test, 0 for structural units
  size_t core_index = 0;  // index of core in words
};

struct Case {
  uint32_t address = 0;
  uint64_t seed = 0;
  Profile profile = Profile::kExact;
  std::vector<Unit> units;
  std::vector<uint32_t> helper;  // empty or ends with blr
  std::shared_ptr<State> init;   // explicit start state for minimized repros
  std::string origin;            // how the case was made
};

std::vector<uint32_t> MainWords(const Case& c) {
  std::vector<uint32_t> words;
  // A function that calls keeps its LR at 0(r13), outside scratch; r0 is zeroed after the restore
  // since the entry LR differs between the harnesses.
  const bool calls = !c.helper.empty();
  if (calls)
    words = {0x7C0802A6 /* mflr r0 */, 0x900D0000 /* stw r0,0(r13) */};
  for (const auto& u : c.units)
    for (uint32_t w : u.words) {
      if (w == kBlPlaceholder) {
        const uint32_t pc = c.address + 4 * static_cast<uint32_t>(words.size());
        const int32_t disp = static_cast<int32_t>(c.address + kHelperOffset - pc);
        w = 18u << 26 | (static_cast<uint32_t>(disp) & 0x03FFFFFC) | 1;
      }
      words.push_back(w);
    }
  if (calls)
    words.insert(words.end(), {0x800D0000 /* lwz r0,0(r13) */, 0x7C0803A6 /* mtlr r0 */,
                               0x38000000 /* li r0,0 */});
  words.push_back(kBlr);
  return words;
}

struct Options {
  bool game = false;    // ABI clean: no v32-v63 operands, no calls
  bool no_ctr = false;  // loop bodies
  uint32_t forbidden_gprs = (1u << 1) | (1u << 13);
  const std::set<std::string>* exclude = nullptr;
  const std::vector<std::string>* only_names = nullptr;
};

uint32_t g_data_pointer = kDataPointer;  // --alias-stack points memory ops at the stack instead
std::set<std::string> g_only;            // --only: core mnemonics to keep, empty for all
std::set<std::string> g_exclude;         // --exclude: core mnemonics to leave out

bool Skip(const Options& o, const std::string& name) {
  return (o.exclude && o.exclude->contains(name)) || g_exclude.contains(name) ||
         (!g_only.empty() && !g_only.contains(name));
}

bool GprOk(uint32_t r, const Options& o) {
  return r < 32 && ((o.forbidden_gprs >> r) & 1u) == 0;
}

/** A random register op word whose GPR operands avoid r1, r13, and any forbidden_gprs. */
std::optional<Unit> RegOp(Rng& rng, const Pool& pool, const Options& o) {
  const auto& names = o.only_names ? *o.only_names : pool.reg_names;
  if (names.empty())
    return std::nullopt;
  for (int attempt = 0; attempt < 4096; ++attempt) {
    const std::string& name = names[rng.Below(names.size())];
    if (Skip(o, name))
      continue;
    if (o.no_ctr && (name == "mtctr" || name == "mfctr"))
      continue;
    auto by_it = pool.reg_by_name.find(name);
    if (by_it == pool.reg_by_name.end())
      continue;
    const auto& list = by_it->second;
    const Op& op = pool.ops[list[rng.Below(list.size())]];
    for (int t = 0; t < 64; ++t) {
      const uint32_t word =
          static_cast<uint32_t>(op.entry->opcode | (rng.Next() & ~op.entry->mask));
      ppc_insn insn;
      if (DecodeEntry(word, insn) != op.entry || !rex::ppc::vm::Vm::CanLower(word))
        continue;
      bool ok = true;
      for (unsigned k = 0; k < 8 && op.entry->operands[k]; ++k) {
        const int cls = OperandRegisterClass(op.entry, k);
        if ((cls == 1 || cls == 2) && !GprOk(insn.operands[k], o))
          ok = false;
        if (cls == 4 && o.game && insn.operands[k] >= 32 && insn.operands[k] < 64)
          ok = false;
      }
      if (!ok)
        continue;
      return Unit{{word}, name, word, 0};
    }
  }
  return std::nullopt;
}

uint32_t PickGpr(Rng& rng, std::initializer_list<uint32_t> avoid,
                 uint32_t forbidden = (1u << 1) | (1u << 13)) {
  for (;;) {
    const uint32_t r = rng.Below(32);
    if (r == 0 || ((forbidden >> r) & 1u) != 0)
      continue;
    if (std::find(avoid.begin(), avoid.end(), r) != avoid.end())
      continue;
    return r;
  }
}

/** A load or store with its address set up: the base register points into scratch memory. */
std::optional<Unit> MemOp(Rng& rng, const Pool& pool, const Options& o, bool stack) {
  const auto& names = o.only_names ? *o.only_names : pool.mem_names;
  if (names.empty())
    return std::nullopt;
  for (int attempt = 0; attempt < 4096; ++attempt) {
    const std::string& name = names[rng.Below(names.size())];
    if (Skip(o, name))
      continue;
    auto by_it = pool.mem_by_name.find(name);
    if (by_it == pool.mem_by_name.end())
      continue;
    const auto& list = by_it->second;
    const Op& op = pool.ops[list[rng.Below(list.size())]];
    const bool x_form = op.primary == 31 || op.primary == 4;
    const bool ds_form = op.primary == 58 || op.primary == 62;
    const bool multiple = name == "lmw" || name == "stmw";
    if (stack && (x_form || multiple))
      continue;
    for (int t = 0; t < 64; ++t) {
      uint32_t word = static_cast<uint32_t>(op.entry->opcode | (rng.Next() & ~op.entry->mask));
      const uint32_t rt = (word >> 21) & 31;
      const uint32_t base = stack ? 1 : PickGpr(rng, {}, o.forbidden_gprs);
      uint32_t index = 0;
      std::vector<uint32_t> setup;
      word = (word & ~(31u << 16)) | base << 16;
      if (x_form) {
        index = PickGpr(rng, {base}, o.forbidden_gprs);
        if (rng.Chance(10))
          index = 0;
        word = (word & ~(31u << 11)) | index << 11;
        int32_t off = rng.Range(-0x400, 0x400);
        if (rng.Chance(60))
          off &= ~7;
        setup.push_back(Li(index, off));
      } else {
        int32_t disp;
        if (stack)
          disp = op.update ? -8 * rng.Range(1, 32) : rng.Range(-0x100, 0x100);
        else
          disp = rng.Range(-0x400, 0x400);
        if (rng.Chance(60))
          disp &= ~7;
        if (ds_form)
          word = (word & ~0xFFFCu) | (static_cast<uint32_t>(disp) & 0xFFFC);
        else
          word = (word & ~0xFFFFu) | (static_cast<uint32_t>(disp) & 0xFFFF);
      }
      if (!stack) {
        setup.insert(setup.begin(),
                     {Lis(base, g_data_pointer >> 16), Ori(base, base, g_data_pointer & 0xFFFF)});
      }
      ppc_insn insn;
      if (DecodeEntry(word, insn) != op.entry || !rex::ppc::vm::Vm::CanLower(word))
        continue;
      // A GPR target must not be r1, r13, or forbidden, and update forms need RT != RA.
      const bool gpr_target = OperandRegisterClass(op.entry, 0) == 1;
      if (gpr_target && (op.kind == Kind::kLoad || multiple)) {
        if (!GprOk(rt, o) || (op.update && rt == base) || (x_form && rt == index && op.update))
          continue;
        if (multiple && (rt < 14 || base >= rt || (x_form && index >= rt)))
          continue;
      }
      if (multiple && name == "stmw" && rt < 2)
        continue;
      bool ok = true;
      for (unsigned k = 0; k < 8 && op.entry->operands[k]; ++k) {
        const int cls = OperandRegisterClass(op.entry, k);
        if ((cls == 1 || cls == 2) && !GprOk(insn.operands[k], o) && !(stack && insn.operands[k] == 1))
          ok = false;
        if (cls == 4 && o.game && insn.operands[k] >= 32 && insn.operands[k] < 64)
          ok = false;
      }
      if (!ok)
        continue;
      Unit u;
      u.words = setup;
      u.words.push_back(word);
      u.label = name;
      u.core = word;
      u.core_index = u.words.size() - 1;
      return u;
    }
  }
  return std::nullopt;
}

std::optional<Unit> SimpleUnit(Rng& rng, const Pool& pool, const Options& o) {
  const uint32_t pick = rng.Below(100);
  if (pick < 68)
    return RegOp(rng, pool, o);
  if (pick < 92)
    return MemOp(rng, pool, o, false);
  return MemOp(rng, pool, o, true);
}

Unit SkipUnit(Rng& rng, const Pool& pool, const Options& o) {
  // BO 0, 2, 8 and 10 both decrement CTR and test a CR bit (bdnzf, bdzf, bdnzt, bdzt); the
  // "bdz-cond" exclude drops them.
  static constexpr uint32_t kBo[] = {4, 12, 12, 4, 16, 18, 0, 2, 8, 10, 20};
  const bool no_ctr_cond = Skip(o, "bdz-cond");
  uint32_t bo;
  do
    bo = kBo[rng.Below(std::size(kBo))];
  while ((no_ctr_cond && (bo == 0 || bo == 2 || bo == 8 || bo == 10)) ||
         (bo == 20 && Skip(o, "bc-always")));
  const uint32_t k = 1 + rng.Below(3);
  Unit u;
  u.label = "skip";
  // BI is ignored when BO tests no CR bit (16, 18, 20); compilers write 0, the "bc-bi" exclude
  // keeps it 0, otherwise it is random.
  const uint32_t bi = (bo == 16 || bo == 18 || bo == 20) && Skip(o, "bc-bi") ? 0 : rng.Below(32);
  u.words.push_back(Bc(bo, bi, 4 * static_cast<int32_t>(k + 1)));
  Options body = o;
  body.no_ctr = true;
  while (u.words.size() < k + 1)
    if (auto r = RegOp(rng, pool, body))
      u.words.push_back(r->words[0]);
  return u;
}

Unit LoopUnit(Rng& rng, const Pool& pool, const Options& o) {
  const uint32_t x = PickGpr(rng, {});
  const uint32_t k = 1 + rng.Below(3);
  Unit u;
  u.label = "loop";
  u.words = {Li(x, rng.Range(1, 4)), Mtspr(9, x)};
  Options body = o;
  body.no_ctr = true;
  for (uint32_t i = 0; i < k;) {
    if (auto r = rng.Chance(25) ? MemOp(rng, pool, body, false) : RegOp(rng, pool, body)) {
      u.words.insert(u.words.end(), r->words.begin(), r->words.end());
      i += 1;
    }
  }
  const int32_t back = -4 * static_cast<int32_t>(u.words.size() - 2);
  u.words.push_back(Bc(16, 0, back));
  return u;
}

Unit Prologue(Rng& rng) {
  // Defines what the game profile keeps in locals, so no read sees an ABI undefined value.
  Unit u;
  u.label = "prologue";
  u.words = {Mtcrf(0xFF, 3),
             Mtspr(1, 4),
             Mtspr(9, 5),
             Li(0, rng.Range(-50, 50)),
             Li(11, rng.Range(-50, 50)),
             Li(12, rng.Range(-50, 50)),
             Fmr(0, 1 + rng.Below(31))};
  return u;
}

size_t WordCount(const std::vector<Unit>& units) {
  size_t n = 0;
  for (const auto& u : units)
    n += u.words.size();
  return n;
}

Case MakeCase(Rng& rng, const Pool& pool, Profile profile, bool single, uint32_t address,
              const std::set<std::string>* exclude) {
  Case c;
  c.address = address;
  c.seed = rng.Next();
  c.profile = profile;
  c.origin = single ? "single" : "multi";
  Options o;
  o.game = profile == Profile::kGame;
  o.exclude = exclude;
  if (o.game)
    c.units.push_back(Prologue(rng));
  if (single) {
    while (c.units.size() < (o.game ? 2u : 1u))
      if (auto u = SimpleUnit(rng, pool, o))
        c.units.push_back(*u);
    return c;
  }
  const bool helper = !o.game && rng.Chance(35);
  if (helper) {
    std::vector<Unit> hu;
    const size_t n = 2 + rng.Below(6);
    while (hu.size() < n)
      if (auto u = SimpleUnit(rng, pool, o))
        hu.push_back(*u);
    for (const auto& u : hu)
      c.helper.insert(c.helper.end(), u.words.begin(), u.words.end());
    c.helper.push_back(kBlr);
  }
  const size_t target = 20 + rng.Below(36);
  int calls = 0;
  while (WordCount(c.units) < target) {
    const uint32_t pick = rng.Below(100);
    if (pick < 6) {
      c.units.push_back(SkipUnit(rng, pool, o));
    } else if (pick < 10) {
      c.units.push_back(LoopUnit(rng, pool, o));
    } else if (pick < 14 && helper && calls < 2) {
      c.units.push_back(Unit{{kBlPlaceholder}, "call", 0, 0});
      ++calls;
    } else if (auto u = SimpleUnit(rng, pool, o)) {
      c.units.push_back(*u);
    }
  }
  if (helper && calls == 0)
    c.units.push_back(Unit{{kBlPlaceholder}, "call", 0, 0});
  return c;
}

const std::vector<std::string>& FpEdgeRegNames() {
  static const std::vector<std::string> kNames = {
      "fcmpu",  "fcmpo",  "fctiw",  "fctiw.",  "fctiwz", "fctiwz.",
      "fctid",  "fctid.", "fctidz", "fctidz.", "fsel",   "fsel.",
      "fmadds", "fmadds.",
  };
  return kNames;
}

const std::vector<std::string>& FpEdgeMemNames() {
  static const std::vector<std::string> kNames = {
      "lfs", "lfsu", "lfsx", "lfsux", "stfs", "stfsu", "stfsx", "stfsux",
  };
  return kNames;
}

const std::vector<std::string>& VmxEdgeRegNames() {
  static const std::vector<std::string> kNames = {
      // Averages (signed and unsigned, byte/half/word)
      "vavguw", "vavgub", "vavguh", "vavgsw", "vavgsb", "vavgsh",
      // Permutes (VMX and VMX128)
      "vperm", "vperm128", "vpermwi128",
      // Compares (integer signed/unsigned and float, non-recording and recording)
      "vcmpgtub", "vcmpgtub.", "vcmpgtuh", "vcmpgtuh.", "vcmpgtuw", "vcmpgtuw.", "vcmpgtsb",
      "vcmpgtsb.", "vcmpgtsh", "vcmpgtsh.", "vcmpgtsw", "vcmpgtsw.", "vcmpgtfp", "vcmpgtfp.",
      "vcmpgtfp128", "vcmpgtfp128.",
      // Float-to-int and int-to-float conversions (VMX and VMX128)
      "vctsxs", "vctuxs", "vcfpsxws128", "vcfpuxws128", "vcfux", "vcfsx", "vcuxwfp128",
      "vcsxwfp128",
      // Shifts and rotates (byte/half/word/vector/octet, VMX and VMX128)
      "vsl", "vslb", "vslh", "vslw", "vslw128", "vslo", "vslo128", "vsldoi", "vsldoi128", "vsr",
      "vsrb", "vsrh", "vsrw", "vsrw128", "vsrab", "vsrah", "vsraw", "vsraw128", "vsro", "vsro128",
      "vrlh", "vrlw", "vrlw128",
      // Multiply-sum and VMX128 3D/4D dot products
      "vmsummbm", "vmsumshm", "vmsumshs", "vmsumubm", "vmsumuhm", "vmsumuhs", "vmsum3fp128",
      "vmsum4fp128",
      // Saturating integer add/sub (exercises NEON AnyLaneDiffers)
      "vaddubs", "vadduhs", "vadduws", "vaddsbs", "vaddshs", "vaddsws", "vsububs", "vsubuhs",
      "vsubuws", "vsubsbs", "vsubshs", "vsubsws",
  };
  return kNames;
}

Unit MtfsfRoundUnit(Rng& rng, const Options& o, uint32_t new_rn) {
  const uint32_t r_base = PickGpr(rng, {}, o.forbidden_gprs);
  const uint32_t r_val = PickGpr(rng, {r_base}, o.forbidden_gprs);
  const uint32_t f_tmp = o.game ? (1u + rng.Below(31)) : rng.Below(32);
  Unit u;
  u.label = "mtfsf";
  u.words = {
      Lis(r_base, g_data_pointer >> 16),
      Ori(r_base, r_base, g_data_pointer & 0xFFFF),
      Li(r_val, 0),
      Stw(r_val, 0, r_base),
      Li(r_val, static_cast<int32_t>(new_rn & 3u)),
      Stw(r_val, 4, r_base),
      Lfd(f_tmp, 0, r_base),
      Mtfsf(0xFFu, f_tmp),
  };
  u.core = u.words.back();
  u.core_index = u.words.size() - 1;
  return u;
}

/**
 * Generates an FP edge-value case across all 4 FPSCR rounding modes targeting lfs/stfs/fcmpu/
 * fcmpo/fctiw/fctiwz/fctid/fctidz/fsel/fmadds, including sticky-FTZ entry in the game profile.
 */
Case MakeFpEdgeCase(Rng& rng, const Pool& pool, Profile profile, uint32_t address,
                    const std::set<std::string>* exclude, uint32_t rounding_mode, bool nj_mode,
                    const std::string* force_mnemonic = nullptr) {
  Case c;
  c.address = address;
  c.seed = MakeFpEdgeSeed(rng.Next(), rounding_mode, nj_mode);
  c.profile = profile;
  c.origin = "fp-edge";
  Options o;
  o.game = profile == Profile::kGame;
  o.exclude = exclude;
  if (o.game) {
    c.units.push_back(Prologue(rng));
    // In game profile with VSCR[NJ]=1, a preceding VMX FP op activates sticky FTZ before scalar
    // lfs/stfs/fcmp/fcti/fsel, directly exercising SingleToDouble/DoubleToSingle denormal paths.
    if (nj_mode && rng.Chance(65)) {
      const uint32_t vd = rng.Below(32);
      const uint32_t va = rng.Below(32);
      const uint32_t vb = rng.Below(32);
      const uint32_t w = Vaddfp(vd, va, vb);
      c.units.push_back(Unit{{w}, "vaddfp", w, 0});
    }
  }
  if (force_mnemonic) {
    std::vector<std::string> one = {*force_mnemonic};
    Options single_o = o;
    single_o.only_names = &one;
    if (pool.mem_by_name.contains(*force_mnemonic)) {
      if (auto u = MemOp(rng, pool, single_o, false)) {
        c.units.push_back(std::move(*u));
        return c;
      }
    } else if (pool.reg_by_name.contains(*force_mnemonic)) {
      if (auto u = RegOp(rng, pool, single_o)) {
        c.units.push_back(std::move(*u));
        return c;
      }
    }
  }
  Options reg_o = o;
  reg_o.only_names = &FpEdgeRegNames();
  Options mem_o = o;
  mem_o.only_names = &FpEdgeMemNames();

  const bool chain = rng.Chance(40);
  const size_t ops = chain ? (3 + rng.Below(5)) : 1;
  for (size_t i = 0; i < ops; ++i) {
    if (chain && i == ops / 2 && rng.Chance(50) && !Skip(o, "mtfsf")) {
      c.units.push_back(MtfsfRoundUnit(rng, o, (rounding_mode + 1u + rng.Below(3)) & 3u));
    }
    std::optional<Unit> u;
    if (rng.Chance(42))
      u = MemOp(rng, pool, mem_o, false);
    if (!u)
      u = RegOp(rng, pool, reg_o);
    if (!u)
      u = MemOp(rng, pool, mem_o, false);
    if (u)
      c.units.push_back(std::move(*u));
  }
  return c;
}

/**
 * Generates a VMX128 edge-value case targeting vavg*, vperm*, vcmpgt*, vctsxs/vctuxs, vsl*, vsr*,
 * vmsum* / 3D-4D dot products, and saturating integer vector ops with boundary lane values.
 */
Case MakeVmxEdgeCase(Rng& rng, const Pool& pool, Profile profile, uint32_t address,
                     const std::set<std::string>* exclude,
                     const std::string* force_mnemonic = nullptr) {
  Case c;
  c.address = address;
  c.seed = MakeVmxEdgeSeed(rng.Next());
  c.profile = profile;
  c.origin = "vmx-edge";
  Options o;
  o.game = profile == Profile::kGame;
  o.exclude = exclude;
  if (o.game)
    c.units.push_back(Prologue(rng));
  if (force_mnemonic && pool.reg_by_name.contains(*force_mnemonic)) {
    std::vector<std::string> one = {*force_mnemonic};
    Options single_o = o;
    single_o.only_names = &one;
    if (auto u = RegOp(rng, pool, single_o)) {
      c.units.push_back(std::move(*u));
      return c;
    }
  }
  o.only_names = &VmxEdgeRegNames();
  const bool chain = rng.Chance(40);
  const size_t ops = chain ? (3 + rng.Below(5)) : 1;
  for (size_t i = 0; i < ops; ++i) {
    if (auto u = RegOp(rng, pool, o))
      c.units.push_back(std::move(*u));
  }
  return c;
}

/**
 * Generates a structured bounded multi-block loop (mtctr + bdnz) with forward/backward branches
 * and strided scratch memory loads/stores.
 */
Case MakeMultiBlockLoopCase(Rng& rng, const Pool& pool, Profile profile, uint32_t address,
                            const std::set<std::string>* exclude, int pattern_override = -1) {
  Case c;
  c.address = address;
  c.seed = MakeLoopSeed(rng.Next());
  c.profile = profile;
  c.origin = "loop";
  Options o;
  o.game = profile == Profile::kGame;
  o.exclude = exclude;
  if (o.game)
    c.units.push_back(Prologue(rng));

  const uint32_t ptr = PickGpr(rng, {}, o.forbidden_gprs);
  const uint32_t acc = PickGpr(rng, {ptr}, o.forbidden_gprs);
  const uint32_t tmp = PickGpr(rng, {ptr, acc}, o.forbidden_gprs);
  const uint32_t cnt = PickGpr(rng, {ptr, acc, tmp}, o.forbidden_gprs);
  const uint32_t fp_a = o.game ? (1u + rng.Below(15)) : rng.Below(16);
  const uint32_t fp_b = 16u + rng.Below(16);

  Options body = o;
  body.no_ctr = true;
  body.forbidden_gprs |= (1u << ptr) | (1u << acc);

  const int32_t stride = rng.Below(2) ? 4 : 8;
  const uint32_t base_addr = g_data_pointer - 0x200 + 16u * rng.Below(16);
  const int32_t iters = rng.Range(2, 10);
  const uint32_t pattern = pattern_override >= 0 ? static_cast<uint32_t>(pattern_override % 3)
                                                 : rng.Below(3);

  auto emit_body_ops = [&](std::vector<uint32_t>& w, size_t n, size_t max_words) {
    for (size_t i = 0; i < n && w.size() + 6 < max_words; ++i) {
      auto u = rng.Chance(22) ? MemOp(rng, pool, body, false) : RegOp(rng, pool, body);
      if (u && w.size() + u->words.size() < max_words)
        w.insert(w.end(), u->words.begin(), u->words.end());
    }
  };

  auto patch_bc = [](std::vector<uint32_t>& w, size_t at, uint32_t bo, uint32_t bi, size_t target) {
    const int32_t disp = 4 * (static_cast<int32_t>(target) - static_cast<int32_t>(at));
    w[at] = Bc(bo, bi, disp);
  };
  auto patch_b = [](std::vector<uint32_t>& w, size_t at, size_t target) {
    const int32_t disp = 4 * (static_cast<int32_t>(target) - static_cast<int32_t>(at));
    w[at] = B(disp);
  };

  Unit u;
  auto& w = u.words;
  w.push_back(Lis(ptr, base_addr >> 16));
  w.push_back(Ori(ptr, ptr, base_addr & 0xFFFF));

  if (pattern == 0) {
    // Pattern 0: Diamond-in-loop (header -> cond forward -> then/else -> merge -> bdnz back).
    u.label = "loop-diamond";
    w.push_back(Li(cnt, iters));
    w.push_back(Mtspr(9, cnt));
    const size_t header = w.size();
    const bool fp_cmp = rng.Chance(40);
    if (fp_cmp) {
      w.push_back(Lfs(fp_a, 0, ptr));
      w.push_back(Fcmpu(0, fp_a, fp_b));
    } else {
      w.push_back(Lwz(tmp, 0, ptr));
      w.push_back(Cmpwi(0, tmp, rng.Range(-16, 16)));
    }
    const uint32_t bo = rng.Below(2) ? 12u : 4u;
    const uint32_t bi = rng.Below(3);
    const size_t br_else = w.size();
    w.push_back(0);  // patched to bc -> else_block

    // then_block
    emit_body_ops(w, 1 + rng.Below(3), 50);
    w.push_back(Add(acc, acc, tmp));
    if (fp_cmp)
      w.push_back(Stfs(fp_a, 0, ptr));
    else
      w.push_back(Stw(acc, 0, ptr));
    const size_t br_merge = w.size();
    w.push_back(0);  // patched to b -> merge_block

    // else_block
    const size_t else_block = w.size();
    emit_body_ops(w, 1 + rng.Below(3), 76);
    w.push_back(Xor(acc, acc, tmp));
    if (fp_cmp)
      w.push_back(Stfs(fp_b, 0, ptr));
    else
      w.push_back(Stw(tmp, 0, ptr));

    // merge_block
    const size_t merge_block = w.size();
    emit_body_ops(w, 1, 86);
    w.push_back(Addi(ptr, ptr, stride));
    const int32_t back = 4 * (static_cast<int32_t>(header) - static_cast<int32_t>(w.size()));
    w.push_back(Bc(16, 0, back));

    patch_bc(w, br_else, bo, bi, else_block);
    patch_b(w, br_merge, merge_block);
  } else if (pattern == 1) {
    // Pattern 1: Loop with conditional forward early-break AND conditional forward continue.
    u.label = "loop-break";
    w.push_back(Li(cnt, iters));
    w.push_back(Mtspr(9, cnt));
    const size_t header = w.size();
    w.push_back(Lwz(tmp, 0, ptr));
    w.push_back(Add(acc, acc, tmp));
    w.push_back(Cmpwi(0, tmp, rng.Range(-8, 8)));
    const size_t br_break = w.size();
    w.push_back(0);  // patched to bc -> after_loop
    w.push_back(Cmpwi(1, acc, rng.Range(-32, 32)));
    const size_t br_cont = w.size();
    w.push_back(0);  // patched to bc -> latch

    emit_body_ops(w, 2 + rng.Below(3), 76);
    w.push_back(Stw(acc, 0, ptr));

    const size_t latch = w.size();
    w.push_back(Addi(ptr, ptr, stride));
    const int32_t back = 4 * (static_cast<int32_t>(header) - static_cast<int32_t>(w.size()));
    w.push_back(Bc(16, 0, back));

    const size_t after_loop = w.size();
    emit_body_ops(w, 1 + rng.Below(2), 92);

    patch_bc(w, br_break, 12u, 2u, after_loop);             // beq cr0, after_loop
    patch_bc(w, br_cont, rng.Below(2) ? 12u : 4u, 4u, latch);  // blt/bge cr1, latch
  } else {
    // Pattern 2: Two sequential loops (producer writes buffer, consumer reads & reduces).
    u.label = "loop-pipeline";
    const int32_t n = rng.Range(2, 7);
    // Stage 1: producer
    w.push_back(Li(cnt, n));
    w.push_back(Mtspr(9, cnt));
    const size_t h1 = w.size();
    w.push_back(Lwz(tmp, 0, ptr));
    w.push_back(Cmpwi(0, tmp, 0));
    const size_t sk1 = w.size();
    w.push_back(0);  // patched to skip transform
    emit_body_ops(w, 1 + rng.Below(2), 42);
    w.push_back(Xor(tmp, tmp, acc));
    const size_t join1 = w.size();
    w.push_back(Stw(tmp, 0x100, ptr));
    w.push_back(Addi(ptr, ptr, stride));
    w.push_back(Bc(16, 0, 4 * (static_cast<int32_t>(h1) - static_cast<int32_t>(w.size()))));
    patch_bc(w, sk1, rng.Below(2) ? 12u : 4u, rng.Below(3), join1);

    // Stage 2: consumer reads [base+0x100, ...) and reduces
    w.push_back(Lis(ptr, base_addr >> 16));
    w.push_back(Ori(ptr, ptr, base_addr & 0xFFFF));
    w.push_back(Li(cnt, n));
    w.push_back(Mtspr(9, cnt));
    const size_t h2 = w.size();
    w.push_back(Lwz(tmp, 0x100, ptr));
    w.push_back(Add(acc, acc, tmp));
    w.push_back(Cmpwi(0, acc, 0));
    const size_t sk2 = w.size();
    w.push_back(0);
    emit_body_ops(w, 1 + rng.Below(2), 84);
    const size_t join2 = w.size();
    w.push_back(Stw(acc, 0, ptr));
    w.push_back(Addi(ptr, ptr, stride));
    w.push_back(Bc(16, 0, 4 * (static_cast<int32_t>(h2) - static_cast<int32_t>(w.size()))));
    patch_bc(w, sk2, rng.Below(2) ? 12u : 4u, rng.Below(3), join2);
  }

  c.units.push_back(std::move(u));
  return c;
}

// ---------------------------------------------------------------------------------------------
// Codegen: one image per profile, every case main at its slot and helper at slot + 0x200.

codegen::RecompilerConfig ConfigFor(Profile profile) {
  codegen::RecompilerConfig config;
  if (profile == Profile::kExact) {
    config.vector_math = {
        codegen::VectorMath::kExact, codegen::VectorMath::kExact, codegen::VectorMath::kExact,
        codegen::VectorMath::kExact, codegen::VectorMath::kExact, codegen::VectorMath::kExact,
        codegen::VectorMath::kExact, codegen::VectorMath::kExact, codegen::VectorMath::kExact};
    config.ctr_as_local_variable = false;
    config.xer_as_local_variable = false;
    config.reserved_register_as_local_variable = false;
    config.skip_msr = false;
    config.cr_registers_as_local_variables = false;
    config.non_argument_registers_as_local_variables = false;
    config.non_volatile_registers_as_local_variables = false;
    config.no_phys_alias = false;
    config.fpcr_sticky_ftz = false;
    config.forward_stack_stores = true;
  }
  return config;
}

/** Emitted C++ per guest function address. */
std::unordered_map<uint32_t, std::string> Emit(const std::vector<Case*>& cases, Profile profile) {
  std::unordered_map<uint32_t, std::string> out;
  if (cases.empty())
    return out;
  uint32_t lo = UINT32_MAX;
  uint32_t hi = 0;
  for (const Case* c : cases) {
    lo = std::min(lo, c->address);
    hi = std::max(hi, c->address + kSlotBytes);
  }
  std::vector<uint8_t> image(hi - lo, 0);
  auto put = [&](uint32_t address, const std::vector<uint32_t>& words) {
    for (size_t i = 0; i < words.size(); ++i) {
      const uint32_t be = std::byteswap(words[i]);
      std::memcpy(image.data() + (address - lo) + 4 * i, &be, 4);
    }
  };
  for (uint32_t a = lo; a < hi; a += 4)
    put(a, {kBlr});  // padding returns, so nothing falls through into the next slot
  std::map<size_t, std::string> symbols;
  for (const Case* c : cases) {
    put(c->address, MainWords(*c));
    symbols[c->address] = std::format("test_{:X}", c->address);
    if (!c->helper.empty()) {
      put(c->address + kHelperOffset, c->helper);
      symbols[c->address + kHelperOffset] = std::format("test_{:X}", c->address + kHelperOffset);
    } else {
      symbols[c->address + kHelperOffset] = std::format("test_{:X}", c->address + kHelperOffset);
    }
  }
  codegen::StubModule module;
  module.Load(lo, image.data(), image.size());
  module.SetName("fz");
  auto ctx =
      codegen::CodegenContext::Create(codegen::BinaryView::FromModule(module), ConfigFor(profile));
  codegen::AnalyzeTestBinary(ctx, "fz", symbols, lo, image.data(), image.size());
  codegen::EmitContext emit_ctx{ctx.GetBinary(), ctx.GetConfig(), ctx.graph, ctx.GetLimits(), 0,
                                nullptr};
  for (const auto& [addr, node] : ctx.graph.GetFunctions())
    out[static_cast<uint32_t>(addr)] = node->EmitCpp(emit_ctx);
  return out;
}

std::string FnName(uint32_t address) {
  return std::format("fz_{:X}", address);
}

std::string RenderConfigHeader() {
  codegen::TemplateRegistry registry;
  nlohmann::json data;
  data["image_base"] = "82010000";
  data["image_size"] = "1000000";
  data["code_base"] = "82010000";
  data["code_size"] = "1000000";
  return codegen::RenderWithJSON(registry, "test/ppc_config_h", data);
}

constexpr const char* kIncludes =
    "#include \"ppc_config.h\"\n#include <rex/ppc/hook.h>\n#include <rex/ppc/call.h>\n"
    "#include <rex/ppc/context.h>\n#include <rex/ppc/fpu.h>\n#include <rex/ppc/stack.h>\n"
    "#include <rex/ppc/vmx.h>\n#include <rex/types.h>\n";

/** Source of one translation unit: every function of the cases, and a table of mains. */
std::string UnitSource(const std::vector<Case*>& cases,
                       const std::unordered_map<uint32_t, std::string>& code,
                       const std::string& table) {
  std::string decl, body;
  for (const Case* c : cases) {
    for (uint32_t a : {c->address, c->address + kHelperOffset}) {
      auto it = code.find(a);
      if (it == code.end() || it->second.empty())
        continue;
      decl += std::format("DECLARE_REX_FUNC({});\n", FnName(a));
      body += it->second + "\n";
    }
  }
  std::string src = kIncludes + decl + "\n" + body;
  src += std::format(
      "extern \"C\" __attribute__((visibility(\"default\"))) void* const {}[] = {{\n", table);
  for (const Case* c : cases)
    src += std::format("  reinterpret_cast<void*>(&{}),\n", FnName(c->address));
  src += "};\n";
  return src;
}

// ---------------------------------------------------------------------------------------------
// Compile and load.

struct Toolchain {
  std::string cxx = "clang++";
  std::string flags;  // includes and defines of the runtime headers
  std::string lib_dir;
  std::string opt = "-O2";
};

std::string ReadFile(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

Toolchain LoadToolchain() {
  Toolchain t;
  std::istringstream in(ReadFile(PPC_DIFF_FUZZ_FLAGS_FILE));
  for (std::string line; std::getline(in, line);) {
    // One -I or -D per line; a bare "-I" is an empty list, and the SDK folder clang finds itself.
    if (line.size() > 2 && line.find(".sdk/usr/include") == std::string::npos)
      t.flags += " '" + line + "'";
  }
  t.lib_dir = PPC_DIFF_FUZZ_LIB_DIR;
  return t;
}

std::string ProfileFlags(Profile p) {
  // The SDK builds its own code with a strict FP model; titles build recompiled code with their
  // own flags, so the game profile drops it (clang then contracts a*b+c into fma).
  return p == Profile::kExact ? "-ffp-model=strict -fno-strict-aliasing" : "-fno-strict-aliasing";
}

struct Loaded {
  void* handle = nullptr;
  std::vector<AotFn> fns;
  std::string error;
};

/** Builds and loads one shared library per chunk, up to jobs clang++ at once. */
std::vector<Loaded> CompileChunks(const Toolchain& tc, const fs::path& dir, const std::string& tag,
                                  const std::vector<std::vector<Case*>>& chunks,
                                  const std::vector<std::string>& sources, Profile profile,
                                  unsigned jobs) {
  std::vector<Loaded> loaded(chunks.size());
  std::vector<int> status(chunks.size(), 0);
  std::atomic<size_t> next{0};
  auto worker = [&] {
    for (size_t i; (i = next++) < chunks.size();) {
      const fs::path src = dir / std::format("{}_{}.cpp", tag, i);
      const fs::path lib = dir / std::format("{}_{}.dylib", tag, i);
      std::ofstream(src) << sources[i];
      const std::string cmd = std::format(
          "{} -std=c++23 {} {} -fno-char8_t -fexperimental-library -w -shared -fPIC {} -I'{}' "
          "-o '{}' '{}' -L'{}' -lrexppc -lrexbase -lrexkernel -Wl,-rpath,'{}' 2> '{}.log'",
          tc.cxx, tc.opt, ProfileFlags(profile), tc.flags, dir.string(), lib.string(), src.string(),
          tc.lib_dir, tc.lib_dir, lib.string());
      status[i] = std::system(cmd.c_str());
    }
  };
  std::vector<std::thread> threads;
  for (unsigned j = 0; j < std::max(1u, jobs); ++j)
    threads.emplace_back(worker);
  for (auto& t : threads)
    t.join();
  for (size_t i = 0; i < chunks.size(); ++i) {
    const fs::path lib = dir / std::format("{}_{}.dylib", tag, i);
    if (status[i] != 0) {
      loaded[i].error = "compile failed: " + ReadFile(lib.string() + ".log").substr(0, 4000);
      continue;
    }
    loaded[i].handle = dlopen(lib.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!loaded[i].handle) {
      loaded[i].error = std::string("dlopen failed: ") + dlerror();
      continue;
    }
    auto* table = static_cast<void* const*>(
        dlsym(loaded[i].handle, ("tbl_" + tag + "_" + std::to_string(i)).c_str()));
    if (!table) {
      loaded[i].error = "table symbol missing";
      continue;
    }
    for (size_t k = 0; k < chunks[i].size(); ++k)
      loaded[i].fns.push_back(reinterpret_cast<AotFn>(table[k]));
  }
  return loaded;
}

// ---------------------------------------------------------------------------------------------
// Rounds: codegen, compile and run a set of cases.

struct Result {
  Case* c = nullptr;
  bool compiled = false;
  bool aot_ok = false, vm_ok = false, vmu_ok = false;
  std::vector<FieldDiff> aot_vm;  // AOT against fused VM
  std::vector<FieldDiff> vm_vmu;  // fused VM against unfused VM
  std::string code;               // emitted C++ of the main function
  std::string error;
  std::string aot_fault, vm_fault;
  std::shared_ptr<State> vm_out;
  bool Mismatch() const {
    return compiled && (!aot_vm.empty() || aot_ok != vm_ok || !vm_vmu.empty() || vm_ok != vmu_ok);
  }
};

void WriteCase(std::ostream& o, const Case& c);

struct Runner {
  Toolchain tc;
  fs::path work;
  unsigned jobs = 4;
  size_t chunk = 48;
  int round = 0;
  GuestMemory memory;
  size_t compile_failures = 0;

  std::vector<Result> Run(std::vector<Case>& cases) {
    ++round;
    {
      std::ofstream listing(work / std::format("round{}_cases.txt", round));
      for (const auto& c : cases) {
        listing << std::format("case 0x{:08X} seed 0x{:X} {} {}\n", c.address, c.seed,
                               c.profile == Profile::kExact ? "exact" : "game", c.origin);
        WriteCase(listing, c);
      }
    }
    std::vector<Result> results(cases.size());
    for (size_t i = 0; i < cases.size(); ++i)
      results[i].c = &cases[i];
    for (Profile profile : {Profile::kExact, Profile::kGame}) {
      std::vector<Case*> subset;
      std::vector<size_t> index;
      for (size_t i = 0; i < cases.size(); ++i)
        if (cases[i].profile == profile) {
          subset.push_back(&cases[i]);
          index.push_back(i);
        }
      if (subset.empty())
        continue;
      const auto emit_start = std::chrono::steady_clock::now();
      const auto code = Emit(subset, profile);
      std::vector<std::vector<Case*>> chunks;
      std::vector<std::string> sources;
      const std::string tag = std::format("r{}{}", round, profile == Profile::kExact ? 'x' : 'g');
      for (size_t at = 0; at < subset.size(); at += chunk) {
        chunks.emplace_back(subset.begin() + at,
                            subset.begin() + std::min(subset.size(), at + chunk));
        sources.push_back(
            UnitSource(chunks.back(), code, std::format("tbl_{}_{}", tag, chunks.size() - 1)));
      }
      const auto emit_end = std::chrono::steady_clock::now();
      auto loaded = CompileChunks(tc, work, tag, chunks, sources, profile, jobs);
      const auto compile_end = std::chrono::steady_clock::now();
      for (Case* c : subset) {
        const auto words = MainWords(*c);
        memory.PutCode(c->address, words.data(), words.size());
        if (!c->helper.empty())
          memory.PutCode(c->address + kHelperOffset, c->helper.data(), c->helper.size());
      }
      rex::ppc::vm::VmOptions fused_opts;
      fused_opts.native_patterns = false;
      fused_opts.log_faults = false;
      rex::ppc::vm::VmOptions unfused_opts = fused_opts;
      unfused_opts.fuse = false;
      rex::ppc::vm::Vm vm(fused_opts), vmu(unfused_opts);
      auto in = std::make_unique<State>();
      auto a = std::make_unique<State>();
      auto u = std::make_unique<State>();
      size_t k = 0;
      for (size_t ch = 0; ch < chunks.size(); ++ch) {
        for (size_t j = 0; j < chunks[ch].size(); ++j, ++k) {
          Result& r = results[index[k]];
          Case* c = chunks[ch][j];
          r.code = code.contains(c->address) ? code.at(c->address) : "";
          if (!loaded[ch].error.empty()) {
            r.error = loaded[ch].error;
            ++compile_failures;
            continue;
          }
          r.compiled = true;
          if (c->init)
            *in = *c->init;
          else
            InitState(c->seed, *in);
          auto v = std::make_shared<State>();
          const auto t_case = std::chrono::steady_clock::now();
          r.aot_ok = RunAot(loaded[ch].fns[j], *in, memory, *a);
          r.aot_fault = LastFault();
          r.vm_ok = RunVm(vm, c->address, *in, memory, *v);
          r.vm_fault = LastFault();
          if (!r.vm_ok && r.vm_fault.empty())
            r.vm_fault = std::format("vm fault at 0x{:08X} word {:08X}",
                                     rex::ppc::vm::Vm::fault_pc(), rex::ppc::vm::Vm::fault_word());
          r.vmu_ok = RunVm(vmu, c->address, *in, memory, *u);
          r.aot_vm = Compare(*a, *v, c->profile);
          r.vm_vmu = Compare(*v, *u, c->profile);
          r.vm_out = v;
          const auto took = std::chrono::steady_clock::now() - t_case;
          if (took > std::chrono::milliseconds(500)) {
            std::printf("    slow case 0x%08X (%lld ms): aot %s, vm %s\n", c->address,
                        static_cast<long long>(
                            std::chrono::duration_cast<std::chrono::milliseconds>(took).count()),
                        r.aot_ok ? "ok" : r.aot_fault.c_str(), r.vm_ok ? "ok" : r.vm_fault.c_str());
          }
        }
      }
      const auto run_end = std::chrono::steady_clock::now();
      auto ms = [](auto d) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(d).count();
      };
      std::printf(
          "  round %d %s: %zu cases, codegen %lld ms, compile %lld ms (%zu units), run %lld ms\n",
          round, profile == Profile::kExact ? "exact" : "game", subset.size(),
          static_cast<long long>(ms(emit_end - emit_start)),
          static_cast<long long>(ms(compile_end - emit_end)), chunks.size(),
          static_cast<long long>(ms(run_end - compile_end)));
      std::fflush(stdout);
    }
    return results;
  }

  uint32_t next_slot = kCodeBase;
  uint32_t Slot() {
    const uint32_t a = next_slot;
    next_slot += kSlotBytes;
    return a;
  }
};

// ---------------------------------------------------------------------------------------------
// Minimization and reporting.

struct Finding {
  std::string key;  // grouping key
  std::string mnemonic;
  std::string kind;  // aot-vm, vm-fusion, fault
  Case repro;        // minimal case
  Result result;     // its run
  std::shared_ptr<State> pre;
  size_t hits = 0;
  bool single_unit = false;  // reproduces as one unit from the pre state
};

std::string FieldClass(const std::string& f) {
  if (f.starts_with("mem"))
    return "mem";
  if (f.starts_with("xer"))
    return f;
  if (f.starts_with("cr"))
    return "cr";
  if (f.starts_with("vscr"))
    return f;
  if (f == "ctr" || f.starts_with("fpscr"))
    return f;
  return f[0] == 'r' ? "gpr" : f[0] == 'f' ? "fpr" : f[0] == 'v' ? "vr" : f;
}

std::string DiffKey(const Result& r) {
  std::set<std::string> classes;
  if (r.aot_ok != r.vm_ok)
    classes.insert(r.aot_ok ? "vm-fault" : "aot-fault");
  for (const auto& d : r.aot_vm)
    classes.insert(FieldClass(d.field));
  if (classes.empty()) {
    for (const auto& d : r.vm_vmu)
      classes.insert("fusion:" + FieldClass(d.field));
    if (r.vm_ok != r.vmu_ok)
      classes.insert("fusion:fault");
  }
  std::string key;
  for (const auto& c : classes)
    key += (key.empty() ? "" : ",") + c;
  return key;
}

/** Lines of emitted code for one instruction: from its comment to the next comment. */
std::string CodeFor(const std::string& code, const std::string& disasm) {
  const std::string needle = "// " + disasm;
  size_t at = code.find(needle);
  if (at == std::string::npos) {
    const std::string name = disasm.substr(0, disasm.find(' '));
    at = code.find("// " + name + " ");
    if (at == std::string::npos)
      return code;
  }
  const size_t line_start = code.rfind('\n', at) + 1;
  size_t end = code.find("\t// ", at + 3);
  const size_t ret = code.find("\treturn;", at);
  if (end == std::string::npos || (ret != std::string::npos && ret < end))
    end = ret;
  return code.substr(line_start, end == std::string::npos ? std::string::npos : end - line_start);
}

std::string StateInputs(const State& s, uint32_t word) {
  // Register operands of the core instruction with their values in the pre state.
  ppc_insn insn;
  const powerpc_opcode* e = DecodeEntry(word, insn);
  if (!e)
    return "";
  std::string text;
  const PPCContext& c = s.ctx;
  std::set<std::string> seen;
  auto gpr = [&](uint32_t i) -> uint64_t {
    if (i == 3)
      return c.r3.u64;
    if (i < 3)
      return (&c.r0)[i].u64;
    return (&c.r4)[i - 4].u64;
  };
  for (unsigned k = 0; k < 8 && e->operands[k]; ++k) {
    const int cls = OperandRegisterClass(e, k);
    const uint32_t v = insn.operands[k];
    std::string line;
    if (cls == 1 || cls == 2)
      line = std::format("r{}={:016X}", v, gpr(v));
    else if (cls == 3)
      line = std::format("f{}={:016X} ({})", v, (&c.f0)[v].u64, (&c.f0)[v].f64);
    else if (cls == 4) {
      const auto& r = (&c.v0)[v];
      line = std::format("v{}=[{:08X} {:08X} {:08X} {:08X}]", v, r.u32[3], r.u32[2], r.u32[1],
                         r.u32[0]);
    }
    if (!line.empty() && seen.insert(line).second)
      text += "    " + line + "\n";
  }
  const uint32_t rn = PPCFPSCRRegister::Platform::kHostToGuest
      [(c.fpscr.csr & PPCFPSCRRegister::kRoundMaskVal) >> PPCFPSCRRegister::kRoundShift];
  const uint32_t fz = (c.fpscr.csr & PPCFPSCRRegister::kFlushMask) != 0 ? 1u : 0u;
  text += std::format(
      "    cr=0x{:08X} xer.so/ov/ca={}/{}/{} ctr={:016X} vscr.nj={} sat={} fpscr.rn={} fz={}\n",
      c.GetCR(), c.xer.so, c.xer.ov, c.xer.ca, c.ctr.u64, c.vscr.nj, c.vscr.sat, rn, fz);
  return text;
}

void WriteCase(std::ostream& o, const Case& c) {
  const auto words = MainWords(c);
  for (size_t i = 0; i < words.size(); ++i)
    o << std::format("    {:08X}  {:08X}  {}\n", c.address + 4 * i, words[i],
                     Disasm(words[i], c.address + 4 * static_cast<uint32_t>(i)));
  if (!c.helper.empty()) {
    o << "    helper:\n";
    for (size_t i = 0; i < c.helper.size(); ++i)
      o << std::format("    {:08X}  {:08X}  {}\n", c.address + kHelperOffset + 4 * i, c.helper[i],
                       Disasm(c.helper[i]));
  }
}

struct Coverage {
  std::map<std::string, size_t> core_by_name;
  size_t functions = 0, words = 0, units = 0;
  void Add(const Case& c) {
    ++functions;
    words += MainWords(c).size() + c.helper.size();
    units += c.units.size();
    for (const auto& u : c.units)
      if (u.core)
        ++core_by_name[u.label];
  }
};

int EmitCorpus(const fs::path& dir, uint64_t seed, size_t count) {
  const Pool pool = BuildPool();
  // Mnemonics whose AOT and VM results differ today (see the sweep report); the corpus keeps to
  // the families that match so any new divergence fails the test.
  static const std::set<std::string> kExclude = {
#define PPC_DIFF_FUZZ_ALL_PROFILES
#include "known_divergent.inc"
#undef PPC_DIFF_FUZZ_ALL_PROFILES
  };
  static const std::set<std::string> kExcludeGame = [] {
    std::set<std::string> names = {
#define PPC_DIFF_FUZZ_ALL_PROFILES
#include "known_divergent.inc"
#undef PPC_DIFF_FUZZ_ALL_PROFILES
#define PPC_DIFF_FUZZ_GAME_PROFILE
#include "known_divergent.inc"
#undef PPC_DIFF_FUZZ_GAME_PROFILE
    };
    return names;
  }();
  Rng rng{seed};
  std::vector<Case> cases;
  uint32_t address = kCodeBase;
  for (size_t i = 0; i < count; ++i) {
    const uint32_t pick = static_cast<uint32_t>(i % 10);
    const Profile p = pick == 9 ? Profile::kGame : Profile::kExact;
    const bool single = pick < 6;
    cases.push_back(
        MakeCase(rng, pool, p, single, address, p == Profile::kGame ? &kExcludeGame : &kExclude));
    address += kSlotBytes;
  }
  // Deterministic edge-case & multi-block loop replay corpus guarding FP edge values (all 4 FPSCR
  // rounding modes + sticky FTZ), VMX128 edge values (every target mnemonic), and all 3 structured
  // counted multi-block loop patterns.
  {
    std::vector<std::string> fp_all;
    for (const auto& n : FpEdgeMemNames())
      if (pool.mem_by_name.contains(n) && !kExclude.contains(n))
        fp_all.push_back(n);
    for (const auto& n : FpEdgeRegNames())
      if (pool.reg_by_name.contains(n) && !kExclude.contains(n))
        fp_all.push_back(n);
    for (size_t i = 0; i < fp_all.size(); ++i) {
      for (uint32_t rn = 0; rn < 4; ++rn) {
        cases.push_back(MakeFpEdgeCase(rng, pool, Profile::kExact, address, &kExclude, rn,
                                       ((i + rn) & 1u) != 0, &fp_all[i]));
        address += kSlotBytes;
      }
    }
    for (size_t i = 0; i < 20; ++i) {
      const Profile p = (i < 8) ? Profile::kExact : Profile::kGame;
      cases.push_back(MakeFpEdgeCase(rng, pool, p, address,
                                     p == Profile::kGame ? &kExcludeGame : &kExclude,
                                     static_cast<uint32_t>(i & 3u), ((i >> 2) & 1u) != 0));
      address += kSlotBytes;
    }
  }
  {
    for (const auto& n : VmxEdgeRegNames()) {
      if (!pool.reg_by_name.contains(n) || kExclude.contains(n))
        continue;
      cases.push_back(MakeVmxEdgeCase(rng, pool, Profile::kExact, address, &kExclude, &n));
      address += kSlotBytes;
    }
    for (size_t i = 0; i < 20; ++i) {
      const Profile p = (i < 8) ? Profile::kExact : Profile::kGame;
      cases.push_back(MakeVmxEdgeCase(rng, pool, p, address,
                                      p == Profile::kGame ? &kExcludeGame : &kExclude));
      address += kSlotBytes;
    }
  }
  for (size_t i = 0; i < 60; ++i) {
    const Profile p = (i % 4 == 3) ? Profile::kGame : Profile::kExact;
    cases.push_back(MakeMultiBlockLoopCase(rng, pool, p, address,
                                           p == Profile::kGame ? &kExcludeGame : &kExclude,
                                           static_cast<int>(i % 3)));
    address += kSlotBytes;
  }
  fs::create_directories(dir);
  std::string decl, body, table, words;
  size_t word_at = 0;
  std::vector<std::string> rows;
  for (Profile profile : {Profile::kExact, Profile::kGame}) {
    std::vector<Case*> subset;
    for (auto& c : cases)
      if (c.profile == profile)
        subset.push_back(&c);
    const auto code = Emit(subset, profile);
    for (Case* c : subset) {
      for (uint32_t a : {c->address, c->address + kHelperOffset}) {
        auto it = code.find(a);
        if (it == code.end() || it->second.empty())
          continue;
        decl += std::format("DECLARE_REX_FUNC({});\n", FnName(a));
        body += it->second + "\n";
      }
      const auto main_words = MainWords(*c);
      const size_t main_at = word_at;
      for (uint32_t w : main_words)
        words += std::format("0x{:08X}u,", w), ++word_at;
      const size_t helper_at = word_at;
      for (uint32_t w : c->helper)
        words += std::format("0x{:08X}u,", w), ++word_at;
      rows.push_back(std::format(
          "  {{\"{}\", &{}, kWords + {}, {}, kWords + {}, {}, 0x{:X}u, 0x{:X}ull, "
          "ppcfuzz::Profile::{}}},\n",
          FnName(c->address), FnName(c->address), main_at, main_words.size(), helper_at,
          c->helper.size(), c->address, c->seed, profile == Profile::kExact ? "kExact" : "kGame"));
    }
  }
  std::ofstream(dir / "ppc_config.h") << RenderConfigHeader();
  std::ofstream src(dir / "aot_vm_diff_corpus.cpp");
  src << "// Generated by ppc_diff_fuzz --emit-corpus. Do not edit.\n";
  src << kIncludes << "#include \"diff_fuzz_runtime.h\"\n\n" << decl << "\n" << body;
  src << "\nnamespace {\nconst uint32_t kWords[] = {" << words << "};\n}\n\n";
  src << "extern const ppcfuzz::CorpusCase kAotVmCorpus[] = {\n";
  for (const auto& r : rows)
    src << r;
  src << "};\nextern const size_t kAotVmCorpusSize = " << rows.size() << ";\n";
  std::printf("corpus: %zu cases, %zu guest words, %zu names excluded (%zu in the game profile)\n",
              rows.size(), word_at, kExclude.size(), kExcludeGame.size());
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  uint64_t seed = 0xBA067;
  size_t n_single = 3000, n_multi = 1500, n_game_single = 500, n_game_multi = 500;
  size_t n_fp_edge = 0, n_vmx_edge = 0, n_loops = 0;
  size_t n_game_fp_edge = 0, n_game_vmx_edge = 0, n_game_loops = 0;
  unsigned jobs = 4;
  fs::path work = "ppc_diff_fuzz_work";
  fs::path findings_path;
  fs::path corpus_dir;
  size_t corpus_cases = 400;
  std::string opt = "-O2";
  for (int i = 1; i < argc; ++i) {
    const std::string_view a = argv[i];
    auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
    if (a == "--seed")
      seed = std::stoull(next(), nullptr, 0);
    else if (a == "--single")
      n_single = std::stoul(next());
    else if (a == "--multi")
      n_multi = std::stoul(next());
    else if (a == "--game-single")
      n_game_single = std::stoul(next());
    else if (a == "--game-multi")
      n_game_multi = std::stoul(next());
    else if (a == "--fp-edge")
      n_fp_edge = std::stoul(next());
    else if (a == "--vmx-edge")
      n_vmx_edge = std::stoul(next());
    else if (a == "--loops")
      n_loops = std::stoul(next());
    else if (a == "--game-fp-edge")
      n_game_fp_edge = std::stoul(next());
    else if (a == "--game-vmx-edge")
      n_game_vmx_edge = std::stoul(next());
    else if (a == "--game-loops")
      n_game_loops = std::stoul(next());
    else if (a == "--jobs")
      jobs = static_cast<unsigned>(std::stoul(next()));
    else if (a == "--work")
      work = next();
    else if (a == "--findings")
      findings_path = next();
    else if (a == "--emit-corpus")
      corpus_dir = next();
    else if (a == "--corpus-cases")
      corpus_cases = std::stoul(next());
    else if (a == "--opt")
      opt = next();
    else if (a == "--alias-stack")
      g_data_pointer = kStackPointer - 0x100;  // non-r1 stores land on live stack slots
    else if (a == "--exclude") {
      std::istringstream names(next());
      for (std::string n; std::getline(names, n, ',');)
        g_exclude.insert(n);
    } else if (a == "--only") {
      std::istringstream names(next());
      for (std::string n; std::getline(names, n, ',');)
        g_only.insert(n);
    } else {
      std::fprintf(stderr, "unknown option %s\n", argv[i]);
      return 2;
    }
  }
  if (!corpus_dir.empty())
    return EmitCorpus(corpus_dir, seed, corpus_cases);

  fs::create_directories(work);
  if (findings_path.empty())
    findings_path = work / "findings.md";
  Runner runner;
  runner.tc = LoadToolchain();
  runner.tc.opt = opt;
  runner.work = work;
  runner.jobs = jobs;
  std::ofstream(work / "ppc_config.h") << RenderConfigHeader();

  const Pool pool = BuildPool();
  std::printf(
      "opcode pool: %zu Xenon table entries, %zu lowered forms (%zu register op names, "
      "%zu memory op names), %zu denied, %zu names the VM does not lower\n",
      pool.xenon_entries, pool.ops.size(), pool.reg_names.size(), pool.mem_names.size(),
      pool.denied, pool.unlowered.size());

  Rng rng{seed};
  std::vector<Case> cases;
  auto add = [&](size_t n, Profile p, bool single) {
    for (size_t i = 0; i < n; ++i)
      cases.push_back(MakeCase(rng, pool, p, single, runner.Slot(), nullptr));
  };
  add(n_single, Profile::kExact, true);
  add(n_multi, Profile::kExact, false);
  add(n_game_single, Profile::kGame, true);
  add(n_game_multi, Profile::kGame, false);
  for (size_t i = 0; i < n_fp_edge; ++i)
    cases.push_back(MakeFpEdgeCase(rng, pool, Profile::kExact, runner.Slot(), nullptr,
                                   static_cast<uint32_t>(i & 3u), ((i >> 2) & 1u) != 0));
  for (size_t i = 0; i < n_vmx_edge; ++i)
    cases.push_back(MakeVmxEdgeCase(rng, pool, Profile::kExact, runner.Slot(), nullptr));
  for (size_t i = 0; i < n_loops; ++i)
    cases.push_back(MakeMultiBlockLoopCase(rng, pool, Profile::kExact, runner.Slot(), nullptr));
  for (size_t i = 0; i < n_game_fp_edge; ++i)
    cases.push_back(MakeFpEdgeCase(rng, pool, Profile::kGame, runner.Slot(), nullptr,
                                   static_cast<uint32_t>(i & 3u), ((i >> 2) & 1u) != 0));
  for (size_t i = 0; i < n_game_vmx_edge; ++i)
    cases.push_back(MakeVmxEdgeCase(rng, pool, Profile::kGame, runner.Slot(), nullptr));
  for (size_t i = 0; i < n_game_loops; ++i)
    cases.push_back(MakeMultiBlockLoopCase(rng, pool, Profile::kGame, runner.Slot(), nullptr));
  Coverage cov;
  for (const auto& c : cases)
    cov.Add(c);
  std::printf("generated %zu functions, %zu guest instructions, %zu units, %zu mnemonics\n",
              cov.functions, cov.words, cov.units, cov.core_by_name.size());

  auto results = runner.Run(cases);
  size_t mismatches = 0, aot_faults = 0, vm_faults = 0;
  for (const auto& r : results) {
    mismatches += r.Mismatch();
    aot_faults += r.compiled && !r.aot_ok;
    vm_faults += r.compiled && !r.vm_ok;
  }
  std::printf("sweep: %zu mismatching functions, %zu AOT faults, %zu VM faults, %zu not compiled\n",
              mismatches, aot_faults, vm_faults, runner.compile_failures);

  // Minimize: the first unit prefix that diverges, then that unit alone from the VM pre state.
  std::map<std::string, Finding> findings;
  std::vector<Case> prefixes;
  struct Origin {
    size_t result;
    size_t units;
  };
  std::vector<Origin> origins;
  std::map<std::string, size_t> per_key;
  size_t per_profile[2] = {0, 0};
  size_t minimized = 0;
  for (size_t i = 0; i < results.size(); ++i) {
    const Result& r = results[i];
    if (!r.Mismatch())
      continue;
    // Keep minimization bounded: a few cases per kind of difference and origin/mnemonic hint.
    std::string hint = r.c->origin;
    if (r.c->units.size() == 1)
      hint += ":" + r.c->units[0].label;
    else if (r.c->units.size() == 2 && r.c->units[0].label == "prologue")
      hint += ":" + r.c->units[1].label;
    const std::string fault_key = hint + "|" + r.aot_fault.substr(0, 60) + "|" + DiffKey(r) +
                                  (r.c->profile == Profile::kGame ? "|game" : "|exact");
    if (++per_key[fault_key] > 6 || ++per_profile[static_cast<int>(r.c->profile)] > 400)
      continue;
    ++minimized;
    const Case& c = *r.c;
    for (size_t k = 1; k <= c.units.size(); ++k) {
      Case p = c;
      p.units.resize(k);
      p.address = runner.Slot();
      p.origin = "prefix";
      prefixes.push_back(std::move(p));
      origins.push_back({i, k});
    }
  }
  auto prefix_results = runner.Run(prefixes);
  std::vector<Case> singles;
  struct SingleOrigin {
    size_t result;
    size_t unit;
    std::shared_ptr<State> pre;
  };
  std::vector<SingleOrigin> single_origins;
  {
    std::map<size_t, size_t> first;  // result index -> first diverging prefix index
    for (size_t j = 0; j < prefix_results.size(); ++j)
      if (prefix_results[j].Mismatch() && !first.contains(origins[j].result))
        first[origins[j].result] = j;
    for (const auto& [ri, j] : first) {
      const Case& c = *results[ri].c;
      const size_t unit = origins[j].units - 1;
      std::shared_ptr<State> pre;
      if (unit == 0) {
        pre = std::make_shared<State>();
        if (c.init)
          *pre = *c.init;
        else
          InitState(c.seed, *pre);
      } else {
        pre = prefix_results[j - 1].vm_out;
      }
      Case s;
      s.address = runner.Slot();
      s.profile = c.profile;
      s.units = {c.units[unit]};
      s.helper = c.helper;
      s.init = pre;
      s.origin = "unit";
      // The game profile needs its prologue to define locals before the unit reads them.
      if (c.profile == Profile::kGame && unit != 0)
        s.units.insert(s.units.begin(), c.units[0]);
      singles.push_back(std::move(s));
      single_origins.push_back({ri, unit, pre});
    }
  }
  auto single_results = runner.Run(singles);
  for (size_t j = 0; j < single_results.size(); ++j) {
    const auto& so = single_origins[j];
    const Result& orig = results[so.result];
    const Case& oc = *orig.c;
    const Unit& unit = oc.units[so.unit];
    const bool reproduces = single_results[j].Mismatch();
    const Result& shown = reproduces ? single_results[j] : orig;
    std::string kind = DiffKey(shown);
    std::string mnemonic = unit.label;
    if (!reproduces)
      mnemonic += " (needs prefix)";
    const std::string key = std::format("{} | {} | {}", mnemonic, kind,
                                        oc.profile == Profile::kExact ? "exact" : "game");
    auto [it, fresh] = findings.try_emplace(key);
    Finding& f = it->second;
    ++f.hits;
    const size_t size_now = reproduces ? MainWords(singles[j]).size() : MainWords(oc).size();
    if (fresh || size_now < MainWords(f.repro).size()) {
      f.key = key;
      f.mnemonic = mnemonic;
      f.kind = kind;
      f.repro = reproduces ? singles[j] : oc;
      f.result = shown;
      f.pre = reproduces ? so.pre : nullptr;
      f.single_unit = reproduces;
    }
  }
  // Mismatches whose prefixes all matched (flaky or order dependent) are listed as such.
  size_t unexplained = 0;
  std::set<size_t> tried;
  for (const auto& o2 : origins)
    tried.insert(o2.result);
  for (size_t i = 0; i < results.size(); ++i)
    if (results[i].Mismatch() && tried.contains(i)) {
      bool any = false;
      for (const auto& so : single_origins)
        any |= so.result == i;
      unexplained += !any;
    }

  // Report.
  std::ofstream o(findings_path);
  o << "# ppc_diff_fuzz findings\n\n";
  o << std::format(
      "seed 0x{:X}, {} functions ({} exact single, {} exact multi, {} game single, {} game multi, "
      "{} exact fp-edge, {} exact vmx-edge, {} exact loops, {} game fp-edge, {} game vmx-edge, "
      "{} game loops), {} guest instructions, {} units, {} distinct core mnemonics\n\n",
      seed, cov.functions, n_single, n_multi, n_game_single, n_game_multi, n_fp_edge, n_vmx_edge,
      n_loops, n_game_fp_edge, n_game_vmx_edge, n_game_loops, cov.words, cov.units,
      cov.core_by_name.size());
  o << std::format(
      "opcode pool: {} Xenon entries, {} lowered forms, {} register op names, {} memory "
      "op names, {} denied by the generator\n\n",
      pool.xenon_entries, pool.ops.size(), pool.reg_names.size(), pool.mem_names.size(),
      pool.denied);
  o << std::format(
      "sweep: {} mismatching functions, {} AOT faults, {} VM faults, {} not compiled, "
      "{} mismatches with no diverging prefix\n\n",
      mismatches, aot_faults, vm_faults, runner.compile_failures, unexplained);
  {
    std::map<std::string, size_t> faults;
    for (const auto& r : results) {
      if (!r.aot_fault.empty())
        ++faults["aot: " + r.aot_fault];
      if (!r.vm_fault.empty())
        ++faults["vm: " + r.vm_fault.substr(0, r.vm_fault.find(" at 0x"))];
    }
    o << "## Faults in the sweep (functions)\n\n```\n";
    for (const auto& [m, n] : faults)
      o << std::format("{:6} {}\n", n, m);
    o << "```\n\n";
  }
  o << std::format("minimized {} mismatching functions (at most 6 per kind, 300 per profile)\n\n",
                   minimized);
  o << "## Findings (grouped by mnemonic, differing state, profile)\n\n";
  std::vector<const Finding*> sorted;
  for (const auto& [k, f] : findings)
    sorted.push_back(&f);
  std::sort(sorted.begin(), sorted.end(), [](auto* a, auto* b) { return a->hits > b->hits; });
  for (const Finding* f : sorted) {
    o << std::format("### {}\n\nhits: {}, reproduces alone from the pre state: {}\n\n", f->key,
                     f->hits, f->single_unit ? "yes" : "no");
    o << "```\n";
    WriteCase(o, f->repro);
    o << "```\n";
    const Unit* core = nullptr;
    for (const auto& u : f->repro.units)
      if (u.core && (u.label == f->mnemonic || f->mnemonic.starts_with(u.label)))
        core = &u;
    if (f->pre && core) {
      o << "inputs (pre state):\n```\n" << StateInputs(*f->pre, core->core) << "```\n";
      o << "AOT C++:\n```cpp\n" << CodeFor(f->result.code, Disasm(core->core)) << "```\n";
    }
    if (!f->result.aot_vm.empty() || f->result.aot_ok != f->result.vm_ok)
      o << std::format(
          "AOT vs VM (aot ok {}, vm ok {}):\n```\n{}{}{}```\n", f->result.aot_ok, f->result.vm_ok,
          f->result.aot_fault.empty() ? "" : "  aot fault: " + f->result.aot_fault + "\n",
          f->result.vm_fault.empty() ? "" : "  vm fault: " + f->result.vm_fault + "\n",
          FormatDiffs(f->result.aot_vm));
    if (!f->result.vm_vmu.empty() || f->result.vm_ok != f->result.vmu_ok)
      o << std::format("VM fused vs unfused:\n```\n{}```\n",
                       FormatDiffs(f->result.vm_vmu, "fused", "unfused"));
    o << "\n";
  }
  o << "## Coverage (core instructions generated per mnemonic)\n\n```\n";
  for (const auto& [n, k] : cov.core_by_name)
    o << std::format("{:<14} {}\n", n, k);
  o << "```\n\n## Xenon mnemonics the VM does not lower (not fuzzed)\n\n```\n";
  for (const auto& n : pool.unlowered)
    o << n << "\n";
  o << "```\n";
  if (runner.compile_failures) {
    for (const auto& r : results)
      if (!r.error.empty()) {
        o << "\n## First compile error\n\n```\n" << r.error << "\n```\n";
        break;
      }
  }
  std::printf("%zu finding groups, written to %s\n", findings.size(), findings_path.c_str());
  return 0;
}
