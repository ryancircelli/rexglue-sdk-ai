// SPDX-License-Identifier: BSD-3-Clause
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
#include <atomic>
#include <condition_variable>
#include <limits>
#include <optional>
#include <system_error>
#include <thread>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include <rex/memory/mapped_ptr.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/title_exit.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/logging/log_category.h>
#include "xam/categories.h"
#include <rex/xam/text_input.h>
#include <rex/string/text.h>

#include "xam/xam_ui.h"
#include <rex/ppc/hook.h>
#include <rex/types.h>
#include <rex/kernel/types/status.h>
#include <rex/platform/thread.h>
#include <rex/platform/sync.h>
#include <rex/ui/ui_system.h>
#include "xam/stub_log.h"
#include <rex/kernel/thread_state.h>
#include <rex/utility.h>
#include <rex/kernel/object/notification_broadcaster.h>
#include "xam/xam_module.h"
#include "xam/xam_state.h"
#include "xam/xam_bodies.h"

namespace rex {
namespace xam {

using namespace rex::kernel;

namespace {

class ScopedTitleInputBlock : public rex::NonCopyable {
 public:
  ScopedTitleInputBlock() : input_(CurrentXAM().GetInput()) {
    if (input_) {
      input_->AcquireUIBlock();
    }
  }
  ~ScopedTitleInputBlock() {
    if (input_) {
      input_->ReleaseUIBlock();
    }
  }

 private:
  rex::hid::IInputSystem* input_;
};

bool HasWindow() {
  rex::ui::IUISystem* user_interface = CurrentXAM().GetUI();
  return user_interface != nullptr && user_interface->HasWindow();
}

struct PromptWait {
  std::mutex mutex;
  bool abandoned = false;
  kernel::X_RESULT result = kernel::X_ERROR_CANCELLED;
  std::unique_ptr<rex::platform::Event> done = rex::platform::Event::CreateManualResetEvent(false);
};

class PromptShown : public rex::NonCopyable {
 public:
  explicit PromptShown(PromptWait& wait) : wait_(wait) { CurrentXAM().IncrementShownPrompts(); }
  ~PromptShown() {
    std::lock_guard lock(wait_.mutex);
    wait_.abandoned = true;
    CurrentXAM().DecrementShownPrompts();
  }

 private:
  PromptWait& wait_;
};

template <std::invocable<const ui::PromptResult&> F>
kernel::X_RESULT XAMPromptAndWait(const ui::PromptConfig& config, const F& complete) {
  ScopedTitleInputBlock input_block;
  auto wait = std::make_shared<PromptWait>();
  PromptShown shown(*wait);
  CurrentXAM().GetUI()->ShowPrompt(config, [wait, &complete](const ui::PromptResult& prompt) {
    std::lock_guard lock(wait->mutex);
    if (wait->abandoned) {
      return;
    }
    wait->result = complete(prompt);
    wait->done->Set();
  });
  CurrentTitle().threads.GetObjectWaiter().WaitHostObject(wait->done.get(),
                                                          std::chrono::milliseconds::max());
  std::lock_guard lock(wait->mutex);
  return wait->result;
}

}  // namespace

template <typename Close>
kernel::X_RESULT XAMDispatchPrompt(ui::PromptConfig config, Close close, u32 overlapped) {
  auto pre = []() { CurrentTitle().notifier.BroadcastNotification(0x9, true); };
  auto post = []() {
    CurrentTitle().threads.SleepCurrentThread(std::chrono::milliseconds(100));
    CurrentTitle().notifier.BroadcastNotification(0x9, false);
  };
  if constexpr (std::is_invocable_r_v<kernel::X_RESULT, Close&, const ui::PromptResult&, u32&,
                                      u32&>) {
    auto run = [config = std::move(config), close = std::move(close)](
                   u32& extended_error, u32& length) -> kernel::X_RESULT {
      return XAMPromptAndWait(config, [&](const ui::PromptResult& prompt) {
        return close(prompt, extended_error, length);
      });
    };
    if (!overlapped) {
      pre();
      u32 extended_error = 0;
      u32 length = 0;
      auto result = run(extended_error, length);
      post();
      return result;
    }
    CurrentTitle().overlapped_dispatcher.CompleteDeferred(
        overlapped,
        [run = std::move(run)]() mutable {
          u32 extended_error = 0;
          u32 length = 0;
          const kernel::X_RESULT result = run(extended_error, length);
          return kernel::CompletionOptions{
              .result = result, .extended_error = extended_error, .length = length};
        },
        pre, post);
    return kernel::X_ERROR_IO_PENDING;
  } else {
    auto run = [config = std::move(config), close = std::move(close)]() -> kernel::X_RESULT {
      return XAMPromptAndWait(config,
                              [&](const ui::PromptResult& prompt) { return close(prompt); });
    };
    if (!overlapped) {
      pre();
      auto result = run();
      post();
      return result;
    }
    CurrentTitle().overlapped_dispatcher.CompleteDeferred(
        overlapped,
        [run = std::move(run)]() mutable {
          return kernel::CompletionOptions{.result = run(), .length = 0};
        },
        pre, post);
    return kernel::X_ERROR_IO_PENDING;
  }
}

kernel::X_RESULT XAMDispatchHeadless(const std::function<kernel::X_RESULT()>& run_callback,
                                     u32 overlapped) {
  auto pre = []() {
    REXXAM_DEBUG("XAMDispatchHeadless: Broadcasting XN_SYS_UI = true");
    CurrentTitle().notifier.BroadcastNotification(0x9, true);
  };
  auto post = []() {
    CurrentTitle().threads.SleepCurrentThread(std::chrono::milliseconds(100));
    REXXAM_DEBUG("XAMDispatchHeadless: Broadcasting XN_SYS_UI = false");
    CurrentTitle().notifier.BroadcastNotification(0x9, false);
  };
  if (!overlapped) {
    pre();
    auto result = run_callback();
    post();
    return result;
  } else {
    CurrentTitle().overlapped_dispatcher.CompleteDeferred(
        overlapped,
        [run_callback]() {
          return kernel::CompletionOptions{.result = run_callback(), .length = 0};
        },
        pre, post);
    return kernel::X_ERROR_IO_PENDING;
  }
}

u32 XamIsUIActive_entry() {
  return XAMIsUIActive();
}

namespace {

u32 ShowMessageBox(MappedWString title_ptr, MappedWString text_ptr, u32 button_count,
                   MappedU32 button_ptrs, u32 active_button, MappedU32 result_ptr,
                   MappedVoid overlapped) {
  std::string title;
  if (title_ptr) {
    title = rex::string::ToUTF8(rex::memory::load_and_swap<std::u16string>(
        CurrentTitle().membase.TranslateVirtual(title_ptr.GetGuestAddress())));
  }
  std::string text_str =
      text_ptr ? rex::string::ToUTF8(rex::memory::load_and_swap<std::u16string>(
                     CurrentTitle().membase.TranslateVirtual(text_ptr.GetGuestAddress())))
               : "";

  std::vector<std::string> buttons;
  for (u32 i = 0; i < button_count; ++i) {
    u32 button_ptr = button_ptrs[i];
    auto button = rex::memory::load_and_swap<std::u16string>(
        CurrentTitle().membase.TranslateVirtual(button_ptr));
    buttons.push_back(rex::string::ToUTF8(button));
  }

  kernel::X_RESULT result;
  if (GetXAMSettings().headless->Get() || !HasWindow()) {
    auto run = [result_ptr, active_button]() -> kernel::X_RESULT {
      *result_ptr = static_cast<u32>(active_button);
      return kernel::X_ERROR_SUCCESS;
    };
    result = XAMDispatchHeadless(run, overlapped.GetGuestAddress());
  } else {
    ui::PromptConfig config{
        .title = title.empty() ? "Message Box" : title, .body = text_str, .buttons = buttons};
    auto close = [result_ptr, active_button](const ui::PromptResult& prompt) -> kernel::X_RESULT {
      *result_ptr = prompt.canceled ? static_cast<u32>(active_button) : prompt.button;
      return kernel::X_ERROR_SUCCESS;
    };
    result = XAMDispatchPrompt(std::move(config), close, overlapped.GetGuestAddress());
  }
  return result;
}

}  // namespace

u32 XamShowMessageBoxUI_entry(u32 user_index, MappedWString title_ptr, MappedWString text_ptr,
                              u32 button_count, MappedU32 button_ptrs, u32 active_button, u32 flags,
                              MappedU32 result_ptr, MappedVoid overlapped) {
  REXXAM_DEBUG(
      "XamShowMessageBoxUI({:08X}, {:08X}, {:08X}, {:08X}, {:08X}, {:08X}, {:08X}, {:08X}, {:08X})",
      static_cast<u32>(user_index), title_ptr.GetGuestAddress(), text_ptr.GetGuestAddress(),
      static_cast<u32>(button_count), button_ptrs.GetGuestAddress(),
      static_cast<u32>(active_button), static_cast<u32>(flags), result_ptr.GetGuestAddress(),
      overlapped.GetGuestAddress());
  return ShowMessageBox(title_ptr, text_ptr, button_count, button_ptrs, active_button, result_ptr,
                        overlapped);
}

u32 XamShowMessageBoxUIEx_entry(u32 user_index, MappedWString title_ptr, MappedWString text_ptr,
                                u32 button_count, MappedU32 button_ptrs, u32 active_button,
                                u32 flags, u32 extra, MappedU32 result_ptr, MappedVoid overlapped) {
  REXXAM_DEBUG(
      "XamShowMessageBoxUIEx({:08X}, {:08X}, {:08X}, {:08X}, {:08X}, {:08X}, {:08X}, "
      "{:08X}, {:08X}, {:08X})",
      static_cast<u32>(user_index), title_ptr.GetGuestAddress(), text_ptr.GetGuestAddress(),
      static_cast<u32>(button_count), button_ptrs.GetGuestAddress(),
      static_cast<u32>(active_button), static_cast<u32>(flags), static_cast<u32>(extra),
      result_ptr.GetGuestAddress(), overlapped.GetGuestAddress());
  return ShowMessageBox(title_ptr, text_ptr, button_count, button_ptrs, active_button, result_ptr,
                        overlapped);
}

namespace {

std::atomic<bool> text_input_open_{false};
std::atomic<int64_t> text_input_closed_ms_{std::numeric_limits<int64_t>::min() / 2};

int64_t TextInputNow() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

}  // namespace

bool ShowTextInput(std::string title, std::string default_text, size_t max_length,
                   std::function<void(std::optional<std::string>)> done) {
  bool expected = false;
  if (!text_input_open_.compare_exchange_strong(expected, true)) {
    return false;
  }
  try {
    std::thread([title = std::move(title), default_text = std::move(default_text), max_length,
                 done = std::move(done)]() mutable {
      std::optional<std::string> result;
      XAMState* state = FindCurrentXAM();
      ui::IUISystem* user_interface = state ? state->GetUI() : nullptr;
      if (user_interface && user_interface->HasWindow()) {
        ScopedTitleInputBlock input_block;  // the controller keeps quiet while the keyboard is up
        struct Wait {
          std::mutex mutex;
          std::condition_variable cv;
          bool finished = false;
          std::optional<std::string> text;
        };
        auto wait = std::make_shared<Wait>();
        ui::PromptConfig config{.title = title,
                                .body = "",
                                .buttons = {"OK", "Cancel"},
                                .text_input = true,
                                .default_text = default_text,
                                .max_length = static_cast<u32>(max_length)};
        user_interface->ShowPrompt(config, [wait](const ui::PromptResult& prompt) {
          std::lock_guard lock(wait->mutex);
          if (!prompt.canceled && prompt.button == 0) {
            wait->text = prompt.text;
          }
          wait->finished = true;
          wait->cv.notify_all();
        });
        std::unique_lock lock(wait->mutex);
        wait->cv.wait(lock, [&] { return wait->finished; });
        result = std::move(wait->text);
      }
      text_input_closed_ms_ = TextInputNow();
      text_input_open_ = false;
      done(std::move(result));
    }).detach();
  } catch (const std::system_error&) {
    text_input_open_ = false;
    return false;
  }
  return true;
}

bool TextInputOpen() {
  return text_input_open_.load(std::memory_order_relaxed) ||
         TextInputNow() - text_input_closed_ms_.load(std::memory_order_relaxed) < 300;
}


void FillKeyboardAnswer(char16_t* buffer, size_t buffer_length, std::u16string_view guest_default,
                        std::string_view fallback_text) {
  std::memset(buffer, 0, buffer_length * sizeof(char16_t));
  if (!guest_default.empty()) {
    rex::string::CopyTruncating(buffer, guest_default, buffer_length);
  } else {
    rex::string::CopyAndSwapTruncating(buffer, rex::string::ToUTF16(fallback_text), buffer_length);
  }
}

u32 XamShowKeyboardUI_entry(u32 user_index, u32 flags, MappedWString default_text,
                            MappedWString title, MappedWString description, MappedWString buffer,
                            u32 buffer_length, MappedVoid overlapped) {
  REXXAM_DEBUG("XamShowKeyboardUI({:08X}, {:08X}, {:08X}, {:08X}, {:08X}, {:08X}, {:08X}, {:08X})",
               static_cast<u32>(user_index), static_cast<u32>(flags),
               default_text.GetGuestAddress(), title.GetGuestAddress(),
               description.GetGuestAddress(), buffer.GetGuestAddress(),
               static_cast<u32>(buffer_length), overlapped.GetGuestAddress());
  if (!buffer) {
    return kernel::X_ERROR_INVALID_PARAMETER;
  }

  REX_ASSERT(overlapped.GetGuestAddress() != 0);

  kernel::X_RESULT result;
  if (GetXAMSettings().headless->Get() || !HasWindow()) {
    auto run = [user_index, default_text, buffer, buffer_length]() -> kernel::X_RESULT {
      const auto* profile = CurrentXAM().SignedInProfile(user_index);
      FillKeyboardAnswer(buffer, buffer_length, default_text.GetValue(),
                         profile ? profile->GetName() : "Player");
      return kernel::X_ERROR_SUCCESS;
    };
    result = XAMDispatchHeadless(run, overlapped.GetGuestAddress());
  } else {
    auto close = [buffer, buffer_length](const ui::PromptResult& prompt, u32& extended_error,
                                         u32& length) -> kernel::X_RESULT {
      length = 0;
      if (prompt.canceled || prompt.button != 0) {
        extended_error = kernel::X_ERROR_CANCELLED;
        return kernel::X_ERROR_SUCCESS;
      }
      std::string padded = prompt.text;
      padded.resize(static_cast<size_t>(buffer_length) + 1, '\0');
      auto text = rex::string::ToUTF16(padded);
      rex::string::CopyAndSwapTruncating(buffer, text, buffer_length);
      extended_error = kernel::X_ERROR_SUCCESS;
      return kernel::X_ERROR_SUCCESS;
    };

    std::string title_str =
        title ? rex::string::ToUTF8(rex::memory::load_and_swap<std::u16string>(
                    CurrentTitle().membase.TranslateVirtual(title.GetGuestAddress())))
              : "";
    std::string desc_str =
        description ? rex::string::ToUTF8(rex::memory::load_and_swap<std::u16string>(
                          CurrentTitle().membase.TranslateVirtual(description.GetGuestAddress())))
                    : "";
    std::string def_text_str =
        default_text ? rex::string::ToUTF8(rex::memory::load_and_swap<std::u16string>(
                           CurrentTitle().membase.TranslateVirtual(default_text.GetGuestAddress())))
                     : "";
    if (title_str.empty()) {
      if (desc_str.empty()) {
        title_str = "Keyboard Input";
      } else {
        title_str = desc_str;
        desc_str.clear();
      }
    }

    ui::PromptConfig config{.title = title_str,
                            .body = desc_str,
                            .buttons = {"OK", "Cancel"},
                            .text_input = true,
                            .default_text = def_text_str,
                            .max_length = buffer_length};
    result = XAMDispatchPrompt(std::move(config), close, overlapped.GetGuestAddress());
  }
  return result;
}

u32 XamShowDeviceSelectorUI_entry(u32 user_index, u32 content_type, u32 content_flags,
                                  u64 total_requested, MappedU32 device_id_ptr,
                                  MappedVoid overlapped) {
  REXXAM_DEBUG("XamShowDeviceSelectorUI({:08X}, {:08X}, {:08X}, {:016X}, {:08X}, {:08X})",
               static_cast<u32>(user_index), static_cast<u32>(content_type),
               static_cast<u32>(content_flags), static_cast<u64>(total_requested),
               device_id_ptr.GetGuestAddress(), overlapped.GetGuestAddress());
  return XAMDispatchHeadless(
      [device_id_ptr]() -> kernel::X_RESULT {
        // 0x00000001 is DummyDeviceID::kHDD.
        *device_id_ptr = 0x00000001;
        return kernel::X_ERROR_SUCCESS;
      },
      overlapped.GetGuestAddress());
}

void XamShowDirtyDiscErrorUI_entry(u32 user_index) {
  REXXAM_ERROR("XamShowDirtyDiscErrorUI called! user_index={}", static_cast<u32>(user_index));
  REXXAM_ERROR("This indicates a disc or file read error. Check that all game files exist.");

  if (HasWindow()) {
    XAMDispatchPrompt(
        ui::PromptConfig{.title = "Disc Read Error",
                         .body =
                             "There's been an issue reading content from the game disc.\nThis is "
                             "likely caused by bad or unimplemented file IO calls.",
                         .buttons = {"OK"}},
        [](const ui::PromptResult&) -> kernel::X_RESULT { return kernel::X_ERROR_SUCCESS; }, 0);
  } else {
    REXXAM_ERROR("===========================================");
    REXXAM_ERROR("FATAL: Disc Read Error (no UI to display)");
    REXXAM_ERROR("Check that all game content files are present");
    REXXAM_ERROR("Missing files or bad mounts cause this error");
    REXXAM_ERROR("===========================================");
  }
  CurrentTitle().exit.ExitTitle(rex::kernel::TitleExitReason::kTitleDataError);
}

u32 XamShowPartyUI_entry([[maybe_unused]] u32 r3, [[maybe_unused]] u32 r4) {
  return kernel::X_ERROR_FUNCTION_FAILED;
}

u32 XamShowCommunitySessionsUI_entry([[maybe_unused]] u32 r3, [[maybe_unused]] u32 r4) {
  return kernel::X_ERROR_FUNCTION_FAILED;
}

// Offline: no marketplace. Validate the request, then complete as if the dialog closed.
u32 XamShowMarketplaceDownloadItemsUI_entry(u32 user_index, [[maybe_unused]] u32 ui_type,
                                            MappedU64 offers, u32 num_offers,
                                            MappedU32 hresult_ptr, u32 overlapped_ptr) {
  if (user_index >= 4 || !offers || !num_offers || num_offers > 6) {
    return kernel::X_ERROR_INVALID_PARAMETER;
  }
  if (hresult_ptr) {
    *hresult_ptr = 0;
  }
  if (overlapped_ptr) {
    CurrentTitle().overlapped_dispatcher.Complete(overlapped_ptr,
                                                  {.result = kernel::X_ERROR_SUCCESS});
    return kernel::X_ERROR_IO_PENDING;
  }
  return kernel::X_ERROR_SUCCESS;
}

// ---- Ported from the bo2-360-nx stub backfill (xenia-canary checks, BSD-3-Clause) ----

/**
 * Guide panels with no Live service behind them: no profile -> NO_SUCH_USER, UI already up ->
 * ACCESS_DENIED, else the panel opens and closes at once (XN_SYS_UI true then false).
 */
u32 XamShowOfflinePanelUI_entry(u32 user_index) {
  if (user_index >= 4 || !CurrentXAM().SignedInProfile(user_index)) {
    return X_ERROR_NO_SUCH_USER;
  }
  if (XAMIsUIActive()) {
    return X_ERROR_ACCESS_DENIED;
  }
  CurrentTitle().notifier.BroadcastNotification(0x9, true);
  CurrentTitle().notifier.BroadcastNotification(0x9, false);
  return X_ERROR_SUCCESS;
}

/** No subscription flow exists. Three arguments, no overlapped pointer. */
u32 XamShowGoldUpgradeUI_entry(u32, u32, u32) {
  return X_ERROR_FUNCTION_FAILED;
}

u32 XamShowMultiplayerUpgradeUI_entry(u32 user_index) {
  return XamShowGoldUpgradeUI_entry(user_index, 6, 0);
}

/** Keeps Canary's argument checks; with no marketplace a valid request is an offline panel. */
u32 XamShowMarketplaceUIEx_entry(u32 user_index, u32 type, u64, u32, u32, u32, u32, u32) {
  if (user_index >= 4 || type >= 25) {
    return X_ERROR_INVALID_PARAMETER;
  }
  return XamShowOfflinePanelUI_entry(user_index);
}

u32 XamShowMarketplaceUI_entry(u32 user_index, u32 type, u64 offer, u32 offer_type, u32 category,
                               u32 title) {
  return XamShowMarketplaceUIEx_entry(user_index, type, offer, offer_type, category, 0, 0, title);
}

u32 XamShowMessageBox_entry(u32 user_index, MappedWString title, MappedWString text,
                            u32 button_count, MappedU32 buttons, u32 active_button, u32 flags,
                            MappedU32 result, MappedVoid overlapped) {
  return XamShowMessageBoxUI_entry(user_index, title, text, button_count, buttons, active_button,
                                   flags, result, overlapped);
}

/** The synchronous form: no overlapped, so the box completes before this returns. */
u32 XamShowAndWaitForMessageBoxEx_entry(u32 user_index, MappedWString title, MappedWString text,
                                        u32 button_count, MappedU32 buttons, u32 active_button,
                                        u32 flags, u32 extra, MappedU32 result) {
  return XamShowMessageBoxUIEx_entry(user_index, title, text, button_count, buttons, active_button,
                                     flags, extra, result, MappedVoid{});
}

void XamShowNuiDirtyDiscErrorUI_entry(u32 user_index) {
  XamShowDirtyDiscErrorUI_entry(user_index);
}

u32 XamShowNuiGuideUI_entry(u32, u32) {
  return X_ERROR_ACCESS_DENIED;
}

// XUI heap on the system heap. Sizes are kept so XuiRealloc can copy.
namespace {
std::mutex g_xui_heap_mutex;
std::unordered_map<u32, u32> g_xui_heap;
}  // namespace

u32 XuiAlloc_entry(u32 size) {
  if (!size) {
    return 0;
  }
  const u32 address = CurrentTitle().heap.SystemHeapAlloc(size);
  if (address) {
    std::lock_guard lock(g_xui_heap_mutex);
    g_xui_heap[address] = size;
  }
  return address;
}

void XuiFree_entry(u32 address) {
  {
    std::lock_guard lock(g_xui_heap_mutex);
    if (!g_xui_heap.erase(address)) {
      return;  // not an XUI block: ignore rather than corrupt the heap
    }
  }
  CurrentTitle().heap.SystemHeapFree(address);
}

/** Like realloc: a failed grow leaves the old block valid. */
u32 XuiRealloc_entry(u32 address, u32 size) {
  if (!address) {
    return XuiAlloc_entry(size);
  }
  if (!size) {
    XuiFree_entry(address);
    return 0;
  }
  u32 old_size = 0;
  {
    std::lock_guard lock(g_xui_heap_mutex);
    const auto it = g_xui_heap.find(address);
    if (it == g_xui_heap.end()) {
      return 0;
    }
    old_size = it->second;
  }
  const u32 fresh = XuiAlloc_entry(size);
  if (!fresh) {
    return 0;
  }
  std::memcpy(CurrentTitle().membase.TranslateVirtual<u8*>(fresh),
              CurrentTitle().membase.TranslateVirtual<u8*>(address), std::min(old_size, size));
  XuiFree_entry(address);
  return fresh;
}

/** Copies a UTF-16 string into an XuiAlloc block. */
u32 XuiCopyString_entry(MappedU32 out, MappedWString source) {
  if (!out || !source) {
    return X_E_INVALIDARG;
  }
  const char16_t* chars = source.GetHostPtr();
  u32 length = 0;
  while (chars[length]) {
    ++length;
  }
  const u32 copy = XuiAlloc_entry((length + 1) * 2);
  if (!copy) {
    return 0x8007000E;  // E_OUTOFMEMORY
  }
  std::memcpy(CurrentTitle().membase.TranslateVirtual<u8*>(copy), chars, (length + 1) * 2);
  *out = copy;
  return 0;
}

u32 XuiDefault_True_entry() {
  return 1;
}

/** XuiDefault_False, XuiDefault_IntegerZero, and XuiHandleIsValid (no XUI objects exist). */
u32 XuiDefault_Zero_entry() {
  return 0;
}

}  // namespace xam
}  // namespace rex

REX_XAM_BODY(__imp__XamIsUIActive, rex::xam::XamIsUIActive_entry)
REX_XAM_BODY(__imp__XamShowMessageBoxUI, rex::xam::XamShowMessageBoxUI_entry)
REX_XAM_BODY(__imp__XamShowKeyboardUI, rex::xam::XamShowKeyboardUI_entry)
REX_XAM_BODY(__imp__XamShowDeviceSelectorUI, rex::xam::XamShowDeviceSelectorUI_entry)
REX_XAM_BODY(__imp__XamShowDirtyDiscErrorUI, rex::xam::XamShowDirtyDiscErrorUI_entry)
REX_XAM_BODY(__imp__XamShowPartyUI, rex::xam::XamShowPartyUI_entry)
REX_XAM_BODY(__imp__XamShowCommunitySessionsUI, rex::xam::XamShowCommunitySessionsUI_entry)
REX_XAM_BODY(__imp__XamShowMessageBoxUIEx, rex::xam::XamShowMessageBoxUIEx_entry)
REX_XAM_BODY(__imp__XamShowMarketplaceDownloadItemsUI, rex::xam::XamShowMarketplaceDownloadItemsUI_entry)
REX_XAM_BODY(__imp__XamShowAchievementsUI, rex::xam::XamShowOfflinePanelUI_entry)
REX_XAM_BODY(__imp__XamShowFriendRequestUI, rex::xam::XamShowOfflinePanelUI_entry)
REX_XAM_BODY(__imp__XamShowFriendsUI, rex::xam::XamShowOfflinePanelUI_entry)
REX_XAM_BODY(__imp__XamShowGameInviteUI, rex::xam::XamShowOfflinePanelUI_entry)
REX_XAM_BODY(__imp__XamShowGameVoiceChannelUI, rex::xam::XamShowOfflinePanelUI_entry)
REX_XAM_BODY(__imp__XamShowGamerCardUIForXUID, rex::xam::XamShowOfflinePanelUI_entry)
REX_XAM_BODY(__imp__XamShowMessageComposeUI, rex::xam::XamShowOfflinePanelUI_entry)
REX_XAM_BODY(__imp__XamShowMessagesUI, rex::xam::XamShowOfflinePanelUI_entry)
REX_XAM_BODY(__imp__XamShowPlayerReviewUI, rex::xam::XamShowOfflinePanelUI_entry)
REX_XAM_BODY(__imp__XamShowPlayersUI, rex::xam::XamShowOfflinePanelUI_entry)
REX_XAM_BODY(__imp__XamShowQuickChatUI, rex::xam::XamShowOfflinePanelUI_entry)
REX_XAM_BODY(__imp__XamShowVoiceMailUI, rex::xam::XamShowOfflinePanelUI_entry)
REX_XAM_BODY(__imp__XamShowGoldUpgradeUI, rex::xam::XamShowGoldUpgradeUI_entry)
REX_XAM_BODY(__imp__XamShowMultiplayerUpgradeUI, rex::xam::XamShowMultiplayerUpgradeUI_entry)
REX_XAM_BODY(__imp__XamShowMarketplaceUI, rex::xam::XamShowMarketplaceUI_entry)
REX_XAM_BODY(__imp__XamShowMarketplaceUIEx, rex::xam::XamShowMarketplaceUIEx_entry)
REX_XAM_BODY(__imp__XamShowMessageBox, rex::xam::XamShowMessageBox_entry)
REX_XAM_BODY(__imp__XamShowAndWaitForMessageBoxEx, rex::xam::XamShowAndWaitForMessageBoxEx_entry)
REX_XAM_BODY(__imp__XamShowNuiDirtyDiscErrorUI, rex::xam::XamShowNuiDirtyDiscErrorUI_entry)
REX_XAM_BODY(__imp__XamShowNuiGuideUI, rex::xam::XamShowNuiGuideUI_entry)
REX_XAM_BODY(__imp__XamIsMessageBoxActive, rex::xam::XamIsUIActive_entry)
REX_XAM_BODY(__imp__XamIsNuiUIActive, rex::xam::XamIsUIActive_entry)
REX_XAM_BODY(__imp__XuiAlloc, rex::xam::XuiAlloc_entry)
REX_XAM_BODY(__imp__XuiFree, rex::xam::XuiFree_entry)
REX_XAM_BODY(__imp__XuiRealloc, rex::xam::XuiRealloc_entry)
REX_XAM_BODY(__imp__XuiCopyString, rex::xam::XuiCopyString_entry)
REX_XAM_BODY(__imp__XuiDefault_True, rex::xam::XuiDefault_True_entry)
REX_XAM_BODY(__imp__XuiDefault_False, rex::xam::XuiDefault_Zero_entry)
REX_XAM_BODY(__imp__XuiDefault_IntegerZero, rex::xam::XuiDefault_Zero_entry)
REX_XAM_BODY(__imp__XuiHandleIsValid, rex::xam::XuiDefault_Zero_entry)
