/**
 * @file        tests/unit/ppc/aot_vm_diff_fuzz_test.cpp
 *
 * @copyright   Copyright (c) 2026 ryancircelli
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// Replays the seeded corpus ppc_diff_fuzz --emit-corpus recompiles at build time: each function
// runs as recompiled code and on the zero-JIT VM, fused and unfused, from the same state, and all
// three must leave the same architected state. Mnemonics that diverge today are listed in
// tools/ppc_diff_fuzz/known_divergent.inc and kept out of the corpus.

// SPDX-License-Identifier: BSD-3-Clause

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <string>

#include <rex/ppc/vm/vm.h>

#include "diff_fuzz_runtime.h"

extern const ppcfuzz::CorpusCase kAotVmCorpus[];
extern const size_t kAotVmCorpusSize;

TEST_CASE("Recompiled code and the VM agree on the differential corpus", "[ppc_diff_fuzz]") {
  using namespace ppcfuzz;
  REQUIRE(kAotVmCorpusSize >= 300);
  GuestMemory memory;
  for (size_t i = 0; i < kAotVmCorpusSize; ++i) {
    const CorpusCase& c = kAotVmCorpus[i];
    memory.PutCode(c.address, c.main, c.main_count);
    memory.PutCode(c.address + kHelperOffset, c.helper, c.helper_count);
  }
  rex::ppc::vm::VmOptions fused;
  fused.native_patterns = false;
  fused.log_faults = false;
  rex::ppc::vm::VmOptions unfused = fused;
  unfused.fuse = false;
  rex::ppc::vm::Vm vm(fused), vmu(unfused);
  auto in = std::make_unique<State>();
  auto aot = std::make_unique<State>();
  auto out = std::make_unique<State>();
  auto out_unfused = std::make_unique<State>();
  size_t failures = 0;
  for (size_t i = 0; i < kAotVmCorpusSize; ++i) {
    const CorpusCase& c = kAotVmCorpus[i];
    InitState(c.seed, *in);
    const bool aot_ok = RunAot(c.fn, *in, memory, *aot);
    const bool vm_ok = RunVm(vm, c.address, *in, memory, *out);
    const bool vmu_ok = RunVm(vmu, c.address, *in, memory, *out_unfused);
    const auto diffs = Compare(*aot, *out, c.profile);
    const auto fusion = Compare(*out, *out_unfused, c.profile);
    if (aot_ok && vm_ok && vmu_ok && diffs.empty() && fusion.empty())
      continue;
    ++failures;
    INFO(c.name << " aot_ok=" << aot_ok << " vm_ok=" << vm_ok << " vmu_ok=" << vmu_ok << "\n"
                << FormatDiffs(diffs) << FormatDiffs(fusion, "fused", "unfused"));
    CHECK(false);
    if (failures > 10)
      break;
  }
  CHECK(failures == 0);
}
