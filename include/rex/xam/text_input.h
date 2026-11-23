// SPDX-License-Identifier: 0BSD
#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>

#include <rex/platform.h>

namespace rex::xam {

REX_XAM_API bool ShowTextInput(std::string title, std::string default_text, size_t max_length,
                   std::function<void(std::optional<std::string>)> done);
REX_XAM_API bool TextInputOpen();

}  // namespace rex::xam
