/**
 * @file        ui/prompt.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <concepts>
#include <string>
#include <type_traits>
#include <vector>

#include <rex/types.h>
#include <rex/ui/ui_system.h>
#include <rex/ui/dialog.h>
#include <rex/utility.h>

namespace rex::hid {
class IInputSystem;
struct PadState;
}  // namespace rex::hid

namespace rex::ui {

class PromptDone : public rex::MoveOnly {
 public:
  PromptDone() = default;

  template <typename F>
    requires(!std::same_as<std::remove_cvref_t<F>, PromptDone> && std::invocable<F&, PromptResult>)
  PromptDone(F&& done) : done_(std::forward<F>(done)) {}

  PromptDone(PromptDone&& other) noexcept : done_(std::move(other.done_)) { other.done_ = nullptr; }

  PromptDone& operator=(PromptDone&& other) noexcept {
    if (this != &other) {
      (*this)(PromptResult{});
      done_ = std::move(other.done_);
      other.done_ = nullptr;
    }
    return *this;
  }

  ~PromptDone() { (*this)(PromptResult{}); }

  void operator()(PromptResult result) {
    if (!done_) {
      return;
    }
    auto done = std::move(done_);
    done_ = nullptr;
    done(std::move(result));
  }

  explicit operator bool() const { return static_cast<bool>(done_); }

 private:
  rex::MoveOnlyFunction<void(PromptResult)> done_;
};

class PromptDialog final : public DialogBase {
 public:
  /** input: pads that drive the prompt (any user, read through the title's block), or null. */
  PromptDialog(PromptConfig config, PromptDone done, hid::IInputSystem* input = nullptr);
  ~PromptDialog() override;

  void Choose(u32 button, std::string text);
  std::string GetText() const;

  enum PadBits : u32 { kPadLeft = 1, kPadRight = 2, kPadConfirm = 4, kPadCancel = 8 };
  static u32 PadBitsFrom(const hid::PadState& pad);
  /** One pad poll with the held PadBits: moves the focus or answers on a new press. Returns false
   * once it answered. The first poll only records what is held. */
  bool HandlePad(u32 held);
  u32 focused_button() const { return focused_; }

  bool Draw(ImGuiIO& io) override;

 private:
  void Complete(PromptResult result);
  void DrawButtons();
  void DrawInput();
  bool DrawButton(const std::string& label, size_t index);
  u32 PollPads() const;

  PromptConfig config_;
  PromptDone done_;
  std::vector<std::string> buttons_;
  std::vector<char> buffer_;
  std::string label_;
  hid::IInputSystem* input_ = nullptr;
  u32 focused_ = 0;
  u32 pad_held_ = 0;
  bool pad_primed_ = false;
  bool pad_used_ = false;  // a pad press reached this prompt: show the controls hint
  bool opened_ = false;
  bool closing_ = false;
};

}  // namespace rex::ui
