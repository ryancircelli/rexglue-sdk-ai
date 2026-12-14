#include "disasm.h"

#include <limits>
#include <mutex>

#include <rex/types.h>

namespace rex::codegen::detail {

namespace {

void EnsurePPCDisasmIndexInitialized() {
  static std::once_flag once;
  std::call_once(once, InitPPCDisasmIndex);
}

}  // namespace

thread_local DisassemblerEngine g_big_endian_disassembler{BFD_ENDIAN_BIG, nullptr};

DisassemblerEngine::DisassemblerEngine(bfd_endian endian, const char* options) noexcept {
  EnsurePPCDisasmIndexInitialized();
  INIT_DISASSEMBLE_INFO(info, stdout, fprintf);
  info.arch = bfd_arch_powerpc;
  info.endian = endian;
  info.disassembler_options = options;
  // NOLINTNEXTLINE(performance-no-int-to-ptr): disassemble_info carries the dialect as a pointer
  info.private_data = reinterpret_cast<void*>(kXenonDialect);
}

int DisassemblerEngine::Disassemble(const void* code, size_t size, u64 base, ppc_insn& out) {
  if (size < 4 || size > static_cast<size_t>(std::numeric_limits<int>::max())) {
    return 0;
  }

  return FastDecodeInsnPPC(code, info.endian == BFD_ENDIAN_BIG ? 1 : 0, base,
                           static_cast<int>(reinterpret_cast<uintptr_t>(info.private_data)), &out,
                           /*format_op_str=*/1);
}

int DisassemblerEngine::DisassembleNoText(const void* code, size_t size, u64 base, ppc_insn& out) {
  if (size < 4 || size > static_cast<size_t>(std::numeric_limits<int>::max())) {
    return 0;
  }

  return FastDecodeInsnPPC(code, info.endian == BFD_ENDIAN_BIG ? 1 : 0, base,
                           static_cast<int>(reinterpret_cast<uintptr_t>(info.private_data)), &out,
                           /*format_op_str=*/0);
}

int Disassemble(const void* code, u64 base, ppc_insn* out, size_t nOut) {
  for (size_t i = 0; i < nOut; i++) {
    Disassemble(static_cast<const u32*>(code) + i, base, out[i]);
  }
  return static_cast<int>(nOut) * 4;
}

}  // namespace rex::codegen::detail
