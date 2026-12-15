#include "ui/prompt.h"

#include <algorithm>
#include <format>

#include <imgui.h>

#include <rex/hid/input_system.h>
#include <rex/hid/pad.h>
#include <rex/string/text.h>

namespace rex::ui {

namespace {

constexpr u32 kDefaultTextCapacity = 1024;

}  // namespace

PromptDialog::PromptDialog(PromptConfig config, PromptDone done, hid::IInputSystem* input)
    : config_(std::move(config)), done_(std::move(done)), input_(input) {
  if (config_.title.empty()) {
    if (config_.text_input && !config_.body.empty()) {
      config_.title = std::move(config_.body);
      config_.body.clear();
    } else {
      config_.title = config_.text_input ? "Keyboard Input" : "Message Box";
    }
  }
  if (config_.text_input) {
    buttons_ = {"OK", "Cancel"};
    buffer_.assign((config_.max_length != 0 ? config_.max_length : kDefaultTextCapacity) + 1, '\0');
    string::CopyTruncating(buffer_.data(), config_.default_text, buffer_.size());
  } else {
    buttons_ = config_.buttons.empty() ? std::vector<std::string>{"OK"} : config_.buttons;
  }
  label_ = std::format("{}###prompt{}", config_.title, reinterpret_cast<u64>(this));
  focused_ = std::min<u32>(config_.default_button, static_cast<u32>(buttons_.size() - 1));
}

PromptDialog::~PromptDialog() {
  Complete({});
}

void PromptDialog::Complete(PromptResult result) {
  done_(std::move(result));
}

void PromptDialog::Choose(u32 button, std::string text) {
  Complete(PromptResult{.canceled = false, .button = button, .text = std::move(text)});
  closing_ = true;
}

std::string PromptDialog::GetText() const {
  return std::string(buffer_.data());
}

u32 PromptDialog::PadBitsFrom(const hid::PadState& pad) {
  constexpr i16 kDead = 16000;
  u32 bits = 0;
  if ((pad.buttons & hid::kPadDPadLeft) || pad.thumb_lx < -kDead) bits |= kPadLeft;
  if ((pad.buttons & hid::kPadDPadRight) || pad.thumb_lx > kDead) bits |= kPadRight;
  if (pad.buttons & hid::kPadA) bits |= kPadConfirm;
  if (pad.buttons & hid::kPadB) bits |= kPadCancel;
  return bits;
}

u32 PromptDialog::PollPads() const {
  u32 bits = 0;
  if (input_) {
    // Every pad, the iOS touch controller included; the title cannot see them while this is open.
    for (u32 user = 0; user < hid::IInputSystem::kMaxUsers; ++user) {
      if (const auto pad = input_->GetUIState(user)) {
        bits |= PadBitsFrom(*pad);
      }
    }
  }
  return bits;
}

bool PromptDialog::HandlePad(u32 held) {
  // A press already held when the prompt opened (the one that opened it) is not an answer.
  const u32 pressed = pad_primed_ ? held & ~pad_held_ : 0;
  pad_held_ = held;
  pad_primed_ = true;
  pad_used_ = pad_used_ || pressed != 0;
  const u32 last = static_cast<u32>(buttons_.size() - 1);
  if ((pressed & kPadLeft) && focused_ > 0) --focused_;
  if ((pressed & kPadRight) && focused_ < last) ++focused_;
  if (pressed & kPadConfirm) {
    if (config_.text_input && focused_ == 1) {  // Cancel
      Complete({});
      closing_ = true;
    } else {
      Choose(focused_, config_.text_input ? GetText() : std::string{});
    }
    return false;
  }
  if (pressed & kPadCancel) {
    Complete({});
    closing_ = true;
    return false;
  }
  return true;
}

bool PromptDialog::DrawButton(const std::string& label, size_t index) {
  const bool focused = index == focused_;
  if (focused) {
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 3.0f);
    ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(255, 220, 64, 255));
    ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonHovered));
  }
  const bool clicked = ImGui::Button(std::format("{}##{}", label, index).c_str());
  if (focused) {
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar();
  }
  return clicked;
}

void PromptDialog::DrawButtons() {
  for (size_t index = 0; index < buttons_.size(); ++index) {
    if (index != 0) {
      ImGui::SameLine();
    }
    if (DrawButton(buttons_[index], index)) {
      ImGui::CloseCurrentPopup();
      Choose(static_cast<u32>(index), {});
      return;
    }
  }
}

void PromptDialog::DrawInput() {
  const bool entered = ImGui::InputText("##body", buffer_.data(), buffer_.size(),
                                        ImGuiInputTextFlags_EnterReturnsTrue);
  bool accepted = entered;
  if (DrawButton(buttons_[0], 0)) {
    accepted = true;
  }
  ImGui::SameLine();
  if (DrawButton(buttons_[1], 1)) {
    ImGui::CloseCurrentPopup();
    Complete({});
    closing_ = true;
    return;
  }
  if (accepted) {
    ImGui::CloseCurrentPopup();
    Choose(0, GetText());
  }
}

bool PromptDialog::Draw(ImGuiIO& io) {
  (void)io;
  bool first_draw = false;
  if (!opened_) {
    ImGui::OpenPopup(label_.c_str());
    opened_ = true;
    first_draw = true;
  }
  if (!ImGui::BeginPopupModal(label_.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
    Complete({});
    closing_ = true;
    return false;
  }
  if (!config_.body.empty()) {
    // TextWrapped wraps at the window width, which an auto-resizing window takes from its
    // contents, so long text collapsed to one character per line: wrap at a fixed width.
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 32.0f);
    ImGui::TextUnformatted(config_.body.c_str());
    ImGui::PopTextWrapPos();
  }
  if (first_draw) {
    ImGui::SetKeyboardFocusHere();
  }
  if (!HandlePad(PollPads())) {
    ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
    return false;
  }
  if (config_.text_input) {
    DrawInput();
  } else {
    DrawButtons();
  }
  ImGui::Spacing();
  if (pad_used_) {
    ImGui::TextDisabled("D-Pad: Select    A: Confirm    B: Cancel");
  }
  ImGui::EndPopup();
  return !closing_;
}

}  // namespace rex::ui
