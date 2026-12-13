// SPDX-License-Identifier: 0BSD
/**
 * @file        kernel/savepoint/frame_symbols.h
 * @brief       Which host symbols of a recompiled image are recompiled guest code
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstddef>
#include <string_view>

namespace rex::kernel::savepoint {

/**
 * Whether a function in a recompiled image, named as dladdr names it, is recompiled guest code
 * (a frame the save point copies into the band) rather than a native C++ hook (host code).
 *
 * Generated functions have C linkage: `sub_X`, `__imp__sub_X`, `xstart` and C-linkage hooks. C++
 * in the image is a native hook, except the bodies REXGLUE_PATCHABLE_ALL moves behind a patch
 * slot (rex/kernel/patchable_all.h): `static void rex_body_<name>(PPCContext&, uint8_t*)`, which
 * clang mangles `_ZL<length>rex_body_<name>R10PPCContextPh`. LTO may append a `.suffix` to a
 * promoted local symbol. Anything else that starts with `_Z` is host code.
 */
constexpr bool IsRecompiledFrameSymbol(std::string_view symbol) {
  if (!symbol.starts_with("_Z")) {
    return true;
  }
  constexpr std::string_view kLocal = "_ZL";
  constexpr std::string_view kBody = "rex_body_";
  constexpr std::string_view kParameters = "R10PPCContextPh";
  if (!symbol.starts_with(kLocal)) {
    return false;
  }
  symbol.remove_prefix(kLocal.size());
  if (symbol.empty() || symbol.front() == '0') {
    return false;
  }
  size_t length = 0;
  size_t digits = 0;
  while (digits < symbol.size() && symbol[digits] >= '0' && symbol[digits] <= '9') {
    length = length * 10 + size_t(symbol[digits] - '0');
    if (length > symbol.size()) {
      return false;
    }
    ++digits;
  }
  symbol.remove_prefix(digits);
  if (digits == 0 || length <= kBody.size() || length > symbol.size()) {
    return false;
  }
  const std::string_view name = symbol.substr(0, length);
  if (!name.starts_with(kBody)) {
    return false;
  }
  for (const char c : name) {
    const bool identifier = c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                            (c >= 'A' && c <= 'Z');
    if (!identifier) {
      return false;
    }
  }
  symbol.remove_prefix(length);
  if (!symbol.starts_with(kParameters)) {
    return false;
  }
  symbol.remove_prefix(kParameters.size());
  return symbol.empty() || symbol.front() == '.';
}

}  // namespace rex::kernel::savepoint
