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

#include <rex/logging/log_category.h>
#include "kernel/categories.h"
#include <rex/ppc/hook.h>
#include <rex/memory/mapped_ptr.h>
#include <rex/kernel/module.h>
#include <rex/types.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/object/module_object.h>
#include <rex/kernel/types/thread.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/types/status.h>
#include "kernel/stub_log.h"
#include "kernel/module_registry.h"
#include "kernel/title_state.h"
#include "kernel/kernel.h"
#include <rex/kernel/types/xex.h>
#include <rex/kernel/object/object_table.h>

namespace rex::kernel::xboxkrnl {
using namespace rex::kernel;

/** Privilege 6 selects the flag 0x40 (kXEXSystemInsecureSockets). */
u32 XexCheckExecutablePrivilege_entry(u32 privilege) {
  REXKRNL_TRACE(
      "XexCheckExecutablePrivilege "
      "priv={}",
      static_cast<u32>(privilege));
  u32 mask = 1 << privilege;

  auto module = kernel::GetCurrent().GetObjectTable().Get<ModuleObject>(
      kernel::GetCurrent().GetModuleRegistry().GetExecutable().value_or(0));
  if (!module) {
    return 0;
  }

  u32 flags = 0;
  module->OptHeader<u32>(kXEXHeaderSystemFlags, &flags);

  return (flags & mask) > 0;
}

u32 XexGetModuleHandle_entry(MappedString module_name, MappedU32 hmodule_ptr) {
  X_HANDLE module_handle = 0;

  if (!module_name) {
    module_handle = kernel::GetCurrent().GetModuleRegistry().GetExecutable().value_or(0);
  } else {
    module_handle =
        kernel::GetCurrent().GetModuleRegistry().GetModule(module_name.GetValue()).value_or(0);
  }

  auto module = kernel::GetCurrent().GetObjectTable().Get<ModuleObject>(module_handle);
  if (!module) {
    *hmodule_ptr = 0;
    return X_ERROR_NOT_FOUND;
  }

  *hmodule_ptr = module->hmodule_ptr;

  return X_ERROR_SUCCESS;
}

/**
 * Returns the XEX header base of the module holding `pc`, and its loader entry. Only the title
 * image is looked up; 0 when `pc` is outside it.
 */
u32 XexPcToFileHeader_entry(u32 pc, MappedU32 entry_out) {
  const X_HANDLE handle = kernel::GetCurrent().GetModuleRegistry().GetExecutable().value_or(0);
  auto module = kernel::GetCurrent().GetObjectTable().Get<ModuleObject>(handle);
  if (!module) {
    return 0;
  }
  auto* memory = kernel::GetCurrentState().GetAddressSpace();
  auto* ldr = memory->TranslateVirtual<X_LDR_DATA_TABLE_ENTRY*>(module->hmodule_ptr);
  const u32 base = ldr->image_base;
  if (pc < base || pc - base >= ldr->full_image_size) {
    return 0;
  }
  if (entry_out) {
    *entry_out = module->hmodule_ptr;
  }
  return ldr->xex_header_base;
}

u32 XexGetModuleSection_entry(MappedVoid hmodule, MappedString name, MappedU32 data_ptr,
                              MappedU32 size_ptr) {
  X_STATUS result = X_STATUS_SUCCESS;

  auto module = kernel::GetCurrent().GetObjectTable().Get<ModuleObject>(
      ModuleObject::FromHModule(kernel::GetCurrent(), hmodule));
  if (module) {
    u32 section_data = 0;
    u32 section_size = 0;
    result = module->GetSection(name.GetValue(), &section_data, &section_size);
    if (XSUCCEEDED(result)) {
      *data_ptr = section_data;
      *size_ptr = section_size;
    }
  } else {
    result = X_STATUS_INVALID_HANDLE;
  }

  return result;
}

u32 XexLoadImage_entry(MappedString module_name, [[maybe_unused]] u32 module_flags,
                       [[maybe_unused]] u32 min_version, MappedU32 hmodule_ptr) {
  X_STATUS result = X_STATUS_UNSUCCESSFUL;

  auto& runtime = kernel::GetCurrent();
  auto& modules = static_cast<ModuleRegistry&>(runtime.GetModuleRegistry());
  if (!modules.BeginOperation()) {
    *hmodule_ptr = 0;
    return X_STATUS_UNSUCCESSFUL;
  }
  const rex::ScopeGuard operation([&] { modules.EndOperation(); });
  u32 hmodule = 0;
  {
    std::lock_guard lock(modules.GetLoadCountMutex());
    auto module = runtime.GetObjectTable().Get<ModuleObject>(
        modules.GetModule(module_name.GetValue()).value_or(0));
    if (module) {
      hmodule = module->hmodule_ptr;
      auto ldr_data =
          StateOf(runtime).GetAddressSpace()->TranslateVirtual<X_LDR_DATA_TABLE_ENTRY*>(hmodule);
      ldr_data->load_count++;
      result = X_STATUS_SUCCESS;
    }
  }

  if (!hmodule) {
    auto loaded = modules.LoadUserModule(module_name.GetValue());
    auto user_module =
        runtime.GetObjectTable().Get<ModuleObject>(loaded ? *loaded : static_cast<X_HANDLE>(0));
    if (user_module) {
      hmodule = user_module->hmodule_ptr;
      result = X_STATUS_SUCCESS;
    } else if (!loaded) {
      result = ToXStatus(loaded.error());
    }
  }

  *hmodule_ptr = hmodule;

  return result;
}

u32 XexUnloadImage_entry(MappedVoid hmodule) {
  auto& runtime = kernel::GetCurrent();
  auto& modules = static_cast<ModuleRegistry&>(runtime.GetModuleRegistry());
  if (!modules.BeginOperation()) {
    return X_STATUS_UNSUCCESSFUL;
  }
  const rex::ScopeGuard operation([&] { modules.EndOperation(); });
  const X_HANDLE module_handle = ModuleObject::FromHModule(runtime, hmodule);
  auto module = runtime.GetObjectTable().Get<ModuleObject>(module_handle);
  if (!module) {
    return X_STATUS_INVALID_HANDLE;
  }
  if (module->type == ModuleType::kKernel) {
    return X_STATUS_SUCCESS;
  }

  // Decrement and check under the lock so concurrent unloads cannot both see 0 and double free.
  bool last_ref;
  {
    std::lock_guard lock(modules.GetLoadCountMutex());
    auto ldr_data = hmodule.As<X_LDR_DATA_TABLE_ENTRY*>();
    last_ref = (--ldr_data->load_count == 0);
  }

  if (last_ref) {
    modules.UnloadUserModule(module_handle);
  }

  return X_STATUS_SUCCESS;
}

u32 XexUnloadImageAndExitThread_entry(MappedVoid hmodule, u32 exit_code) {
  XexUnloadImage_entry(hmodule);
  KernelThread::GetCallingThread()->Exit(static_cast<int>(exit_code));
}

u32 XexGetProcedureAddress_entry(MappedVoid hmodule, u32 ordinal, MappedU32 out_function_ptr) {
  REX_ASSERT(ordinal != 0);

  u32 caller_address = 0;
  auto* thread = KernelThread::GetCallingThread();
  if (thread && thread->GetThreadState() && thread->GetThreadState()->GetContext()) {
    caller_address = static_cast<u32>(thread->GetThreadState()->GetContext()->lr);
  }

  bool is_string_name = (ordinal & 0xFFFF0000) != 0;
  auto string_name = reinterpret_cast<const char*>(
      kernel::GetCurrentState().GetAddressSpace()->TranslateVirtual(ordinal));

  X_STATUS result = X_STATUS_INVALID_HANDLE;

  X_HANDLE module_handle = 0;
  if (!hmodule) {
    module_handle = kernel::GetCurrent().GetModuleRegistry().GetExecutable().value_or(0);
  } else {
    module_handle = ModuleObject::FromHModule(kernel::GetCurrent(), hmodule);
  }
  auto module = kernel::GetCurrent().GetObjectTable().Get<ModuleObject>(module_handle);
  if (module) {
    u32 ptr;
    if (is_string_name) {
      ptr = module->GetExportAddress(string_name);
    } else {
      ptr = module->GetExportAddress(kernel::GetCurrent(), ordinal, caller_address);
    }
    if (ptr) {
      *out_function_ptr = ptr;
      result = X_STATUS_SUCCESS;
    } else {
      if (is_string_name) {
        REXKRNL_WARN("ERROR: XexGetProcedureAddress export '{}' in '{}' not found!", string_name,
                     module->name);
      } else {
        REXKRNL_WARN(
            "ERROR: XexGetProcedureAddress ordinal {} (0x{:X}) in '{}' not "
            "found!",
            ordinal, ordinal, module->name);
      }
      *out_function_ptr = 0;
      result = X_STATUS_DRIVER_ENTRYPOINT_NOT_FOUND;
    }
  }

  return result;
}

void ExRegisterTitleTerminateNotification_entry(GuestPtrT<X_EX_TITLE_TERMINATE_REGISTRATION> reg,
                                                u32 create) {
  if (create) {
    kernel::GetCurrentState().RegisterTitleTerminateNotification(reg.GetGuestAddress());
  } else {
    kernel::GetCurrentState().RemoveTitleTerminateNotification(reg.GetGuestAddress());
  }
}

u32 XexLoadImageHeaders_entry(MappedString path, [[maybe_unused]] MappedVoid headers) {
  REX_KERNEL_STUB("XexLoadImageHeaders({})", path.GetValue());
  return X_STATUS_NOT_IMPLEMENTED;
}

}  // namespace rex::kernel::xboxkrnl

REX_EXPORT(__imp__XexCheckExecutablePrivilege,
           rex::kernel::xboxkrnl::XexCheckExecutablePrivilege_entry)
REX_EXPORT(__imp__XexGetModuleHandle, rex::kernel::xboxkrnl::XexGetModuleHandle_entry)
REX_EXPORT(__imp__XexGetModuleSection, rex::kernel::xboxkrnl::XexGetModuleSection_entry)
REX_EXPORT(__imp__XexLoadImage, rex::kernel::xboxkrnl::XexLoadImage_entry)
REX_EXPORT(__imp__XexUnloadImage, rex::kernel::xboxkrnl::XexUnloadImage_entry)
REX_EXPORT(__imp__XexUnloadImageAndExitThread,
           rex::kernel::xboxkrnl::XexUnloadImageAndExitThread_entry)
REX_EXPORT(__imp__XexGetProcedureAddress, rex::kernel::xboxkrnl::XexGetProcedureAddress_entry)
REX_EXPORT(__imp__ExRegisterTitleTerminateNotification,
           rex::kernel::xboxkrnl::ExRegisterTitleTerminateNotification_entry)
REX_EXPORT(__imp__XexLoadImageHeaders, rex::kernel::xboxkrnl::XexLoadImageHeaders_entry)

REX_EXPORT_STUB_RETURN(__imp__XexLoadExecutable, 0xC0000002);
REX_EXPORT_STUB_RETURN(__imp__XexLoadImageFromMemory, 0xC0000002);
REX_EXPORT(__imp__XexPcToFileHeader, rex::kernel::xboxkrnl::XexPcToFileHeader_entry)
REX_EXPORT_STUB_RETURN(__imp__XexRegisterPatchDescriptor, 0xC0000002);
REX_EXPORT_STUB_RETURN(__imp__XexSendDeferredNotifications, 0);
REX_EXPORT_STUB_RETURN(__imp__XexStartExecutable, 0xC0000002);
REX_EXPORT_STUB_RETURN(__imp__XexUnloadTitleModules, 0);
REX_EXPORT_STUB_RETURN(__imp__XexVerifyImageHeaders, 0);
REX_EXPORT_STUB_RETURN(__imp__XexGetModuleImportVersions, 0xC0000225);
REX_EXPORT_STUB_RETURN(__imp__XexActivationGetNonce, 0);
REX_EXPORT_STUB_RETURN(__imp__XexActivationSetLicense, 0);
REX_EXPORT_STUB_RETURN(__imp__XexActivationVerifyOwnership, 0);
REX_EXPORT_STUB_RETURN(__imp__XexDisableVerboseDbgPrint, 0);
REX_EXPORT_STUB_RETURN(__imp__XexImportTraceEnable, 0);
REX_EXPORT_STUB_RETURN(__imp__XexSetExecutablePrivilege, 0);
REX_EXPORT_STUB_RETURN(__imp__XexSetLastKdcTime, 0);
REX_EXPORT_STUB_RETURN(__imp__XexTransformImageKey, 0xC0000002);
REX_EXPORT_STUB_RETURN(__imp__XexShimDisable, 0);
REX_EXPORT_STUB_RETURN(__imp__XexShimEnable, 0);
REX_EXPORT_STUB_RETURN(__imp__XexShimEntryDisable, 0);
REX_EXPORT_STUB_RETURN(__imp__XexShimEntryEnable, 0);
REX_EXPORT_STUB_RETURN(__imp__XexShimEntryRegister, 0);
REX_EXPORT_STUB_RETURN(__imp__XexShimLock, 0);
REX_EXPORT_STUB_RETURN(__imp__XexTitleHash, 0xC0000002);
REX_EXPORT_STUB_RETURN(__imp__XexTitleHashClose, 0);
REX_EXPORT_STUB_RETURN(__imp__XexTitleHashContinue, 0xC0000002);
REX_EXPORT_STUB_RETURN(__imp__XexTitleHashOpen, 0xC0000002);
REX_EXPORT_STUB_RETURN(__imp__XexReserveCodeBuffer, 0xC00000BB);
REX_EXPORT_STUB_RETURN(__imp__XexCommitCodeBuffer, 0xC00000BB);
REX_EXPORT_STUB_RETURN(__imp__XexRegisterUsermodeModule, 0);
REX_EXPORT_STUB_RETURN(__imp__LDICreateDecompression, 0xC0000002);
REX_EXPORT_STUB_RETURN(__imp__LDIDecompress, 0xC0000002);
REX_EXPORT_STUB_RETURN(__imp__LDIDestroyDecompression, 0xC0000002);
REX_EXPORT_STUB_RETURN(__imp__LDIResetDecompression, 0xC0000002);
