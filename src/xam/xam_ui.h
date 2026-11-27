/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2019 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <cstddef>
#include <string_view>

#include <rex/types.h>
#include <rex/platform.h>
#include <rex/kernel/title_runtime.h>

namespace rex {
namespace xam {

/**
 * The answer of a keyboard with no UI (XamShowKeyboardUI), as if the player pressed Done: the
 * game's big-endian default text as is, else fallback_text (the gamertag), byte swapped. An empty
 * answer makes some name prompts ask again forever (Fallout 3's birth scene).
 *
 * @param buffer Guest buffer of buffer_length chars, NUL filled.
 */
REX_XAM_API void FillKeyboardAnswer(char16_t* buffer, size_t buffer_length,
                                    std::u16string_view guest_default,
                                    std::string_view fallback_text);

/** Reports whether an XAM dialog is on screen. */
bool XAMIsUIActive();

}  // namespace xam
}  // namespace rex
