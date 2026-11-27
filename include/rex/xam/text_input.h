// SPDX-License-Identifier: 0BSD
#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include <rex/platform.h>

namespace rex::xam {

REX_XAM_API bool ShowTextInput(std::string title, std::string default_text, size_t max_length,
                   std::function<void(std::optional<std::string>)> done);
REX_XAM_API bool TextInputOpen();

}  // namespace rex::xam/**
 * The answer of a keyboard with no UI (XamShowKeyboardUI), as if the player pressed Done: the
 * game's big-endian default text as is, else fallback_text (the gamertag), byte swapped. An empty
 * answer makes some name prompts ask again forever (Fallout 3's birth scene).
 *
 * @param buffer Guest buffer of buffer_length chars, NUL filled.
 */
REX_XAM_API void FillKeyboardAnswer(char16_t* buffer, size_t buffer_length,
                                    std::u16string_view guest_default,
                                    std::string_view fallback_text);


