// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <rex/bit.h>
#include <rex/memory/endian.h>
#include <rex/memory/virtual_memory.h>
namespace rex::memory {
inline size_t page_size() { return GetPageSize(); }
inline size_t allocation_granularity() { return GetAllocationGranularity(); }

template <typename Dst, typename Src>
void Reinterpret(Dst& REX_RESTRICT_VAR dst, const Src& REX_RESTRICT_VAR src) {
  rex::Reinterpret(dst, src);
}
template <typename Dst, typename Src>
Dst Reinterpret(const Src& REX_RESTRICT_VAR src) {
  return rex::Reinterpret<Dst>(src);
}

using fourcc_t = FourCCT;

template <typename T>
struct le {
  le() : value(0) {}
  le(const T& v) : value(v) {}
  operator T&() { return value; }
  operator const T&() const { return value; }
  T& operator=(const T& v) {
    value = v;
    return value;
  }
  T value;
};
}  // namespace rex::memory
