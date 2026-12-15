/**
 * @file        tests/unit/ui/prompt_dialog_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <memory>
#include <string>

#include <rex/hid/pad.h>
#include <rex/ui/dialog.h>

#include "ui/prompt.h"

using rex::ui::PromptDialog;
using rex::ui::PromptDone;
using rex::ui::PromptResult;

namespace {

struct Answers {
  int calls = 0;
  PromptResult last;

  PromptDone Done() {
    return PromptDone([this](PromptResult result) {
      ++calls;
      last = std::move(result);
    });
  }
};

}  // namespace

REX_TEST_CASE("a prompt completes once with the pressed button", "[ui][prompt]") {
  Answers answers;
  {
    PromptDialog dialog({.title = "Pick", .buttons = {"No", "Yes"}}, answers.Done());
    dialog.Choose(1, {});
    CHECK(answers.calls == 1);
    CHECK_FALSE(answers.last.canceled);
    CHECK(answers.last.button == 1);
  }
  CHECK(answers.calls == 1);
}

REX_TEST_CASE("a text prompt returns the accepted text", "[ui][prompt]") {
  Answers answers;
  PromptDialog dialog({.title = "Name", .text_input = true, .default_text = "abc"}, answers.Done());
  CHECK(dialog.GetText() == "abc");
  dialog.Choose(0, dialog.GetText());
  CHECK(answers.calls == 1);
  CHECK(answers.last.text == "abc");
}

REX_TEST_CASE("a text prompt holds max_length characters", "[ui][prompt]") {
  Answers answers;
  PromptDialog dialog(
      {.title = "Name", .text_input = true, .default_text = "abcdef", .max_length = 3},
      answers.Done());
  CHECK(dialog.GetText() == "abc");
}

REX_TEST_CASE("a prompt destroyed without a button completes cancelled", "[ui][prompt]") {
  Answers answers;
  {
    PromptDialog dialog({.title = "Pick"}, answers.Done());
    CHECK(answers.calls == 0);
  }
  CHECK(answers.calls == 1);
  CHECK(answers.last.canceled);
}

REX_TEST_CASE("a pad moves the prompt focus and clamps at the ends", "[ui][prompt][xam]") {
  Answers answers;
  PromptDialog dialog({.title = "Gamer profile not online",
                       .buttons = {"Connect to Xbox LIVE", "Continue playing offline", "Cancel"},
                       .default_button = 1},
                      answers.Done());
  CHECK(dialog.focused_button() == 1);
  CHECK(dialog.HandlePad(0));
  CHECK(dialog.HandlePad(PromptDialog::kPadRight));
  CHECK(dialog.focused_button() == 2);
  CHECK(dialog.HandlePad(0));
  CHECK(dialog.HandlePad(PromptDialog::kPadRight));
  CHECK(dialog.focused_button() == 2);  // clamped
  CHECK(dialog.HandlePad(PromptDialog::kPadRight));  // held: no repeat
  for (int i = 0; i < 4; ++i) {
    CHECK(dialog.HandlePad(0));
    CHECK(dialog.HandlePad(PromptDialog::kPadLeft));
  }
  CHECK(dialog.focused_button() == 0);  // clamped
  CHECK(answers.calls == 0);
}

REX_TEST_CASE("pad A answers with the focused button and B cancels", "[ui][prompt][xam]") {
  Answers a;
  PromptDialog confirm({.title = "Pick", .buttons = {"No", "Yes"}}, a.Done());
  CHECK(confirm.HandlePad(PromptDialog::kPadConfirm));  // held when opened: ignored
  CHECK(a.calls == 0);
  CHECK(confirm.HandlePad(0));
  CHECK(confirm.HandlePad(PromptDialog::kPadRight));
  CHECK(confirm.HandlePad(0));
  CHECK_FALSE(confirm.HandlePad(PromptDialog::kPadConfirm));
  CHECK(a.calls == 1);
  CHECK_FALSE(a.last.canceled);
  CHECK(a.last.button == 1);

  Answers b;
  PromptDialog cancel({.title = "Pick", .buttons = {"No", "Yes"}}, b.Done());
  CHECK(cancel.HandlePad(0));
  CHECK_FALSE(cancel.HandlePad(PromptDialog::kPadCancel));
  CHECK(b.calls == 1);
  CHECK(b.last.canceled);
}

REX_TEST_CASE("pad bits come from the d-pad, the left stick, A and B", "[ui][prompt]") {
  rex::hid::PadState pad;
  CHECK(PromptDialog::PadBitsFrom(pad) == 0);
  pad.thumb_lx = -20000;
  CHECK(PromptDialog::PadBitsFrom(pad) == PromptDialog::kPadLeft);
  pad.thumb_lx = 8000;  // inside the deadzone
  pad.buttons = rex::hid::kPadDPadRight | rex::hid::kPadA | rex::hid::kPadB;
  CHECK(PromptDialog::PadBitsFrom(pad) ==
        (PromptDialog::kPadRight | PromptDialog::kPadConfirm | PromptDialog::kPadCancel));
}

REX_TEST_CASE("an out-of-range default button focuses the last one", "[ui][prompt]") {
  Answers answers;
  PromptDialog dialog({.title = "Pick", .buttons = {"No", "Yes"}, .default_button = 7},
                      answers.Done());
  CHECK(dialog.focused_button() == 1);
}
