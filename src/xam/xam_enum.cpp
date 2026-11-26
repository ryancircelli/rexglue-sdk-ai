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

#include "xam/xam_state.h"
#include <rex/kernel/object/module_object.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/title_runtime.h>
#include <rex/platform/thread.h>
#include <rex/ppc/call.h>
#include "xam/xam_ui.h"
#include <rex/logging/log_category.h>
#include <rex/ppc/hook.h>
#include <rex/memory/mapped_ptr.h>
#include <rex/kernel/thread_registry.h>
#include <rex/types.h>
#include <rex/kernel/title_runtime.h>
#include "xam/enumerator_object.h"
#include <rex/kernel/types/status.h>

#if REX_PLATFORM_WIN32
#include <rex/platform.h>
#endif

#include <format>
#include "xam/xam_bodies.h"

namespace rex {
namespace xam {

using namespace rex::kernel;

u32 EnumerateItems(u32 handle, u32 flags, MappedVoid buffer_ptr, u32* items_returned,
                   u32 overlapped_ptr) {
  REX_ASSERT(flags == 0);

  if (!CurrentTitle().objects.Get<EnumeratorObject>(handle)) {
    return kernel::X_ERROR_INVALID_HANDLE;
  }

  auto run = [handle, buffer_ptr](u32& extended_error, u32& length,
                                  bool& results_in_buffer) -> kernel::X_RESULT {
    kernel::X_RESULT result;
    u32 item_count = 0;
    auto e = CurrentTitle().objects.Get<EnumeratorObject>(handle);
    if (!e) {
      result = kernel::X_ERROR_INVALID_HANDLE;
    } else if (!buffer_ptr) {
      result = kernel::X_ERROR_INVALID_PARAMETER;
    } else {
      result = e->write_items(buffer_ptr.GetGuestAddress(), buffer_ptr.As<u8*>(), &item_count);
      results_in_buffer = e->results_in_buffer;
    }
    extended_error = kernel::XHRESULTFromWin32(result);
    length = item_count;
    return result;
  };

  if (items_returned) {
    REX_ASSERT(!overlapped_ptr);
    u32 extended_error;
    u32 item_count;
    bool results_in_buffer = false;
    kernel::X_RESULT result = run(extended_error, item_count, results_in_buffer);
    *items_returned = result == kernel::X_ERROR_SUCCESS ? item_count : 0;
    return result;
  } else if (overlapped_ptr) {
    REX_ASSERT(!items_returned);
    CurrentTitle().overlapped_dispatcher.CompleteDeferred(
        overlapped_ptr, [run = std::move(run)]() mutable {
          u32 extended_error = 0;
          u32 length = 0;
          bool results_in_buffer = false;
          const kernel::X_RESULT result = run(extended_error, length, results_in_buffer);
          return kernel::CompletionOptions{.result = result == kernel::X_ERROR_SUCCESS
                                                         ? result
                                                         : kernel::X_ERROR_FUNCTION_FAILED,
                                           .extended_error = extended_error,
                                           .length = results_in_buffer ? 0 : length};
        });
    return kernel::X_ERROR_IO_PENDING;
  } else {
    REX_ASSERT_ALWAYS();
    return kernel::X_ERROR_INVALID_PARAMETER;
  }
}

u32 XamEnumerate_entry(u32 handle, u32 flags, MappedVoid buffer, [[maybe_unused]] u32 buffer_length,
                       MappedU32 items_returned, GuestPtrT<kernel::XOVERLAPPED> overlapped) {
  u32 item_count = 0;
  auto result =
      EnumerateItems(handle, flags, buffer, !overlapped.GetGuestAddress() ? &item_count : nullptr,
                     overlapped.GetGuestAddress());
  if (!overlapped && items_returned) {
    *items_returned = item_count;
  }
  return result;
}

// An empty enumerator: valid handle, no items (offline, nothing to list).
static kernel::X_RESULT CreateEmptyEnumerator(u32* out_handle, const EnumeratorInit& init,
                                       size_t item_size) {
  kernel::X_HANDLE handle = kernel::kXInvalidHandleValue;
  auto result = CreateEnumerator(
      &handle, init,
      EnumeratorObject(1, item_size, [](u32, u8*, u32* written_count) -> u32 {
        if (written_count) {
          *written_count = 0;
        }
        return kernel::X_ERROR_NO_MORE_FILES;
      }));
  if (result == kernel::X_STATUS_NO_MEMORY) {
    return kernel::X_ERROR_NOT_ENOUGH_MEMORY;
  }
  if (kernel::XFAILED(result)) {
    return result;
  }
  *out_handle = handle;
  return kernel::X_ERROR_SUCCESS;
}

// Offline: no profile manager, so the enumerator is valid but lists no accounts.
u32 XamProfileCreateEnumerator_entry([[maybe_unused]] u32 device_id, MappedU32 handle_ptr) {
  if (!handle_ptr) {
    return kernel::X_ERROR_INVALID_PARAMETER;
  }
  u32 handle = 0;
  auto result = CreateEmptyEnumerator(&handle, EnumeratorInit{0xFF, 0xFE, 0x23001, 0x23003, 0}, 0x28);
  if (result == kernel::X_ERROR_SUCCESS) {
    *handle_ptr = handle;
  }
  return result;
}

// Generic enumerator: the guest supplies the item geometry; offline it lists nothing.
u32 XamCreateEnumeratorHandle_entry(u32 user_index, u32 app_id, u32 open_message,
                                    u32 close_message, u32 extra_size, u32 item_count, u32 flags,
                                    MappedU32 out_handle) {
  if (!out_handle || !item_count) {
    return kernel::X_ERROR_INVALID_PARAMETER;
  }
  u32 handle = 0;
  auto result = CreateEmptyEnumerator(
      &handle, EnumeratorInit{user_index, app_id, open_message, close_message, flags}, extra_size);
  if (result == kernel::X_ERROR_SUCCESS) {
    *out_handle = handle;
  }
  return result;
}

u32 XamGetPrivateEnumStructureFromHandle_entry(u32 handle, MappedU32 out_object_ptr) {
  auto e = CurrentTitle().objects.Get<EnumeratorObject>(handle);
  if (!e) {
    return kernel::X_STATUS_INVALID_HANDLE;
  }

  if (auto retained = CurrentTitle().objects.Reference(e.GetSlot()); !retained) {
    return kernel::ToXStatus(retained);
  }

  if (out_object_ptr.GetGuestAddress()) {
    *out_object_ptr = e.GetGuestAddress();
  }

  return kernel::X_STATUS_SUCCESS;
}

}  // namespace xam
}  // namespace rex

REX_XAM_BODY(__imp__XamEnumerate, rex::xam::XamEnumerate_entry)
REX_XAM_BODY(__imp__XamCreateEnumeratorHandle, rex::xam::XamCreateEnumeratorHandle_entry)
REX_XAM_BODY(__imp__XamGetPrivateEnumStructureFromHandle,
             rex::xam::XamGetPrivateEnumStructureFromHandle_entry)
REX_XAM_BODY(__imp__XamProfileCreateEnumerator, rex::xam::XamProfileCreateEnumerator_entry)
