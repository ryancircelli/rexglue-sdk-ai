/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <format>
#include <iterator>
#include <string>

#include <rex/platform/process.h>
#include <rex/logging/log_category.h>
#include "kernel/categories.h"
#include <rex/ppc/hook.h>
#include <rex/memory/mapped_ptr.h>
#include <rex/kernel/thread_registry.h>
#include <rex/types.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/title_exit.h>
#include <rex/kernel/types/thread.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/types/status.h>
#include "kernel/title_state.h"
#include "kernel/kernel.h"

namespace rex::kernel::xboxkrnl {
using namespace rex::kernel;

void DbgBreakPoint_entry() {
  rex::platform::Break();
}

struct X_THREADNAME_INFO {
  be_u32 type;
  be_u32 name_ptr;
  be_u32 thread_id;
  be_u32 flags;
};
REX_STATIC_ASSERT_SIZE(X_THREADNAME_INFO, 0x10);

constexpr size_t kMaxThreadNameLength = 256;

void HandleSetThreadName(GuestPtrT<X_EXCEPTION_RECORD> record) {
  auto thread_info = reinterpret_cast<X_THREADNAME_INFO*>(&record->exception_information[0]);

  // Read only the parameters the record carries (xenia-canary 59496965b): type and name need two, the
  // thread id a third; a shorter record names the calling thread or nothing.
  const u32 count = record->number_parameters;
  if (count < 2 || thread_info->type != 0x1000) {
    return;
  }

  if (!thread_info->name_ptr) {
    REXKRNL_DEBUG("SetThreadName called with null name_ptr");
    return;
  }

  // A title may pass freed memory for the name, which holds junk.
  const char* name_data =
      kernel::GetCurrentState().GetAddressSpace()->TranslateVirtual<const char*>(
          thread_info->name_ptr);
  auto name = std::string(name_data, strnlen(name_data, kMaxThreadNameLength));
  std::replace_if(name.begin(), name.end(), [](auto c) { return c < 32 || c > 127; }, '?');

  ThreadPin thread;
  if (count < 3 || thread_info->thread_id == ~u32{0}) {
    thread = kernel::GetCurrent().GetThreadRegistry().Find(
        KernelThread::GetCallingThread()->GetThreadID());
  } else {
    thread = kernel::GetCurrent().GetThreadRegistry().Find(thread_info->thread_id);
  }

  if (thread) {
    REXKRNL_DEBUG("SetThreadName({}, {})", thread->GetThreadID(), name);
    thread->SetName(name);
  }
}

void HandleCppException(GuestPtrT<X_EXCEPTION_RECORD> record) {
  REX_ASSERT(record->number_parameters == 3);
  REX_ASSERT(record->exception_information[0] == 0x19930520);

  // Name the thrown type (MSVC ThrowInfo -> CatchableTypeArray -> first CatchableType -> TypeDescriptor),
  // so a title dying on an uncaught throw says what it threw. Recompiled code cannot unwind to a catch.
  auto* space = kernel::GetCurrentState().GetAddressSpace();
  auto word = [&](u32 address) -> u32 {
    return address ? u32(*space->TranslateVirtual<const be_u32*>(address)) : 0;
  };
  const u32 throw_info = record->exception_information[2];
  const u32 types = word(throw_info + 12);
  const u32 first = types && word(types) ? word(types + 4) : 0;
  const u32 descriptor = first ? word(first + 4) : 0;
  std::string type = "?";
  if (descriptor) {
    const char* name = space->TranslateVirtual<const char*>(descriptor + 8);
    type.assign(name, strnlen(name, 128));
  }
  REXKRNL_ERROR("RtlRaiseException: uncaught C++ exception, type {}, object {:08X}, throw info {:08X}", type,
                u32(record->exception_information[1]), throw_info);

  rex::platform::Break();
}

void RtlRaiseException_entry(GuestPtrT<X_EXCEPTION_RECORD> record) {
  switch (record->code) {
    case 0x406D1388: {
      HandleSetThreadName(record);
      return;
    }
    case 0xE06D7363: {
      HandleCppException(record);
      return;
    }
    default:
      break;
  }

  // Not handled: log what was raised so a crash is attributable, then break.
  // Adapted from rexglue-sdk d631595 (BSD-3-Clause).
  const u32 count = std::min<u32>(record->number_parameters,
                                  static_cast<u32>(std::size(record->exception_information)));
  std::string parameters;
  for (u32 i = 0; i < count; ++i) {
    parameters += std::format("{}{:08X}", i ? " " : "",
                              static_cast<u32>(record->exception_information[i]));
  }
  REXKRNL_ERROR("RtlRaiseException: code {:08X}, flags {:08X}, address {:08X}, parameters [{}]",
                static_cast<u32>(record->code), static_cast<u32>(record->exception_flags),
                static_cast<u32>(record->exception_address), parameters);

  rex::platform::Break();
}

void KeBugCheckEx_entry(u32 code, u32 param1, u32 param2, u32 param3, u32 param4) {
  REXKRNL_ERROR("*** STOP: 0x{:08X} (0x{:08X}, 0x{:08X}, 0x{:08X}, 0x{:08X})", code, param1, param2,
                param3, param4);
  fflush(stdout);
  if (rex::platform::IsDebuggerAttached()) {
    rex::platform::Break();
  }
  kernel::GetCurrentState().ExitTitle(TitleExitReason::kBugCheck);
}

void KeBugCheck_entry(u32 code) {
  KeBugCheckEx_entry(code, 0, 0, 0, 0);
}

// Logs the failed assertion and continues (a retail kernel would break into the debugger).
void RtlAssert_entry(u32 expr, u32 file, u32 line, u32 msg) {
  auto* memory = kernel::GetCurrentState().GetAddressSpace();
  auto str = [memory](u32 a) {
    return a ? std::string(memory->TranslateVirtual<const char*>(a)) : std::string();
  };
  REXKRNL_WARN("ASSERT: {} ({}:{}) {}", str(expr), str(file), line, str(msg));
}

/** Raises a non-continuable exception carrying `status`. */
void RtlRaiseStatus_entry(u32 status) {
  X_EXCEPTION_RECORD record{};
  record.code = status;
  record.exception_flags = 1;  // EXCEPTION_NONCONTINUABLE
  RtlRaiseException_entry(GuestPtrT<X_EXCEPTION_RECORD>::FromHost(&record));
}

}  // namespace rex::kernel::xboxkrnl

REX_EXPORT(__imp__DbgBreakPoint, rex::kernel::xboxkrnl::DbgBreakPoint_entry)
REX_EXPORT(__imp__RtlRaiseException, rex::kernel::xboxkrnl::RtlRaiseException_entry)
REX_EXPORT(__imp__KeBugCheckEx, rex::kernel::xboxkrnl::KeBugCheckEx_entry)
REX_EXPORT(__imp__KeBugCheck, rex::kernel::xboxkrnl::KeBugCheck_entry)

REX_EXPORT_STUB(__imp__DbgBreakPointWithStatus);
REX_EXPORT_STUB_RETURN(__imp__DbgPrompt, 0);
REX_EXPORT_STUB(__imp__DbgLoadImageSymbols);
REX_EXPORT_STUB(__imp__DbgUnLoadImageSymbols);
REX_EXPORT_STUB(__imp__DmPrintData);

REX_EXPORT_STUB_RETURN(__imp__DumpGetRawDumpInfo, 0xC0000002);
REX_EXPORT_STUB_RETURN(__imp__DumpRegisterDedicatedDataBlock, 0);
REX_EXPORT_STUB_RETURN(__imp__DumpSetCollectionFacility, 0);
REX_EXPORT_STUB_RETURN(__imp__DumpUpdateDumpSettings, 0);
REX_EXPORT_STUB_RETURN(__imp__DumpWriteDump, 0xC0000002);
REX_EXPORT_STUB_RETURN(__imp__DumpXitThread, 0);
REX_EXPORT(__imp__RtlAssert, rex::kernel::xboxkrnl::RtlAssert_entry)
REX_EXPORT(__imp__RtlRaiseStatus, rex::kernel::xboxkrnl::RtlRaiseStatus_entry)
REX_EXPORT_STUB(__imp__RtlRip);
