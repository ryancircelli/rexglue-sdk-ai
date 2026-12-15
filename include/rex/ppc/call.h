/**
 * @file        ppc/call.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

/*
 * Parts of the translation wrappers are based on XenonRecomp and UnleashedRecomp.
 */

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <concepts>
#include <cstdint>
#include <cstring>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <rex/assert.h>
#include <rex/logging/log_category.h>
#include <rex/memory/mapped_ptr.h>
#include <rex/platform/code_scope.h>
#include <rex/ppc/seh.h>
#include <rex/ppc/context.h>
#include <rex/types.h>
#include <rex/ppc/recompiled_code.h>

namespace rex::ppc {

/** Returns a tuple of the argument types of a function pointer. */
template <typename R, typename... T>
constexpr std::tuple<T...> FunctionArgs(R (*)(T...)) noexcept {
  return std::tuple<T...>();
}

template <auto V>
static constexpr decltype(V) constant_v = V;

template <typename T>
static constexpr bool is_float_v = std::is_same_v<T, f32> || std::is_same_v<T, f64>;

template <typename T>
concept BigEndianType = is_be_type_v<T>;

template <typename T>
concept MappedPtrType = memory::is_mapped_ptr_v<T>;

template <typename T>
concept FloatType = is_float_v<T>;

/** A 128 bit vector value, which travels in v1 to v13 or in a 16 byte aligned stack slot pair. */
template <typename T>
concept VectorType = std::is_same_v<std::remove_cvref_t<T>, PPCVRegister>;

/**
 * A structure passed or returned by value in guest layout.
 *
 * @tparam T A trivially copyable structure made of be_ fields.
 */
template <typename T>
struct ByValue {
  T value;
};

template <typename T>
struct IsByValue : std::false_type {};

template <typename T>
struct IsByValue<ByValue<T>> : std::true_type {};

template <typename T>
concept ByValueType = IsByValue<std::remove_cvref_t<T>>::value;

/**
 * Size in bytes of the structure a ByValue holds.
 */
template <ByValueType T>
inline constexpr size_t kByValueSize = sizeof(std::declval<std::remove_cvref_t<T>>().value);

/** A ByValue structure over 8 bytes, returned through a pointer the caller passes. */
template <typename T>
concept HiddenReturnType = ByValueType<T> && kByValueSize<T> > sizeof(u64);

/** Returns the number of 8 byte image slots a structure takes. */
constexpr u32 ByValueSlots(size_t size) {
  return static_cast<u32>((size + sizeof(u64) - 1) / sizeof(u64));
}

/**
 * Reports whether a structure sits at the low end of its slot instead of the start.
 *
 * @return True when the size is a power of 2 under 8.
 */
constexpr bool IsRightJustified(size_t size) {
  return size < sizeof(u64) && std::has_single_bit(size);
}

/** A plain type that is not a pointer, a big endian type, a MappedPtr, a vector or a structure. */
template <typename T>
concept PlainType = !std::is_pointer_v<T> && !BigEndianType<T> && !MappedPtrType<T> &&
                    !VectorType<T> && !ByValueType<T>;

template <auto Func>
struct ArgCountT {
  static constexpr size_t value = std::tuple_size_v<decltype(FunctionArgs(Func))>;
};

/** Where one argument travels in the guest calling convention. */
struct ArgPlace {
  u32 slot{}; /**< First 8 byte image slot the argument takes. */
  u32 slots{};
  i32 gpr{-1};  /**< First integer register index, 0 for r3, or -1 when it is not in one. */
  i32 fpr{-1};  /**< Float register index, 0 for f1, or -1. */
  i32 vr{-1};   /**< Vector register index, 0 for v1, or -1. */
  bool stack{}; /**< True when any part of the argument is in the stack image. */
};

/** Reads and writes function arguments in the guest calling convention. */
struct ArgTranslator {
  /** Number of integer argument registers, r3 to r10. */
  static constexpr size_t kIntegerRegisters = 8;
  /** Number of float argument registers, f1 to f13. */
  static constexpr size_t kFloatRegisters = 13;
  /** Number of vector argument registers, v1 to v13. */
  static constexpr size_t kVectorRegisters = 13;

  /**
   * Returns the integer argument register for an argument image slot. The register is r3 for slot 0
   * through r10 for slot 7.
   *
   * @param slot The slot, under kIntegerRegisters.
   */
  static REX_ALWAYS_INLINE constexpr PPCRegister& GetIntegerRegister(PPCContext& ctx,
                                                                     size_t slot) noexcept {
    switch (slot) {
      case 0:
        return ctx.r3;
      case 1:
        return ctx.r4;
      case 2:
        return ctx.r5;
      case 3:
        return ctx.r6;
      case 4:
        return ctx.r7;
      case 5:
        return ctx.r8;
      case 6:
        return ctx.r9;
      default:
        return ctx.r10;
    }
  }

  /**
   * @param ordinal The float argument index, under kFloatRegisters.
   * @return f1 for index 0 through f13 for index 12.
   */
  static REX_ALWAYS_INLINE constexpr PPCRegister& GetFloatRegister(PPCContext& ctx,
                                                                   size_t ordinal) noexcept {
    switch (ordinal) {
      case 0:
        return ctx.f1;
      case 1:
        return ctx.f2;
      case 2:
        return ctx.f3;
      case 3:
        return ctx.f4;
      case 4:
        return ctx.f5;
      case 5:
        return ctx.f6;
      case 6:
        return ctx.f7;
      case 7:
        return ctx.f8;
      case 8:
        return ctx.f9;
      case 9:
        return ctx.f10;
      case 10:
        return ctx.f11;
      case 11:
        return ctx.f12;
      default:
        return ctx.f13;
    }
  }

  /**
   * @param ordinal The vector argument index, under kVectorRegisters.
   * @return v1 for index 0 through v13 for index 12.
   */
  static REX_ALWAYS_INLINE constexpr PPCVRegister& GetVectorRegister(PPCContext& ctx,
                                                                     size_t ordinal) noexcept {
    switch (ordinal) {
      case 0:
        return ctx.v1;
      case 1:
        return ctx.v2;
      case 2:
        return ctx.v3;
      case 3:
        return ctx.v4;
      case 4:
        return ctx.v5;
      case 5:
        return ctx.v6;
      case 6:
        return ctx.v7;
      case 7:
        return ctx.v8;
      case 8:
        return ctx.v9;
      case 9:
        return ctx.v10;
      case 10:
        return ctx.v11;
      case 11:
        return ctx.v12;
      default:
        return ctx.v13;
    }
  }

  /**
   * Returns the guest address of an argument image slot past the integer registers.
   *
   * @param ctx The register file at the callee's entry.
   * @param slot The slot, at least kIntegerRegisters.
   */
  static REX_ALWAYS_INLINE constexpr u32 GetStackSlotAddress(const PPCContext& ctx,
                                                             size_t slot) noexcept {
    return ctx.r1.u32 + 0x50 + static_cast<u32>((slot - kIntegerRegisters) * 8);
  }

  /**
   * Reads an integer argument from its register or its stack slot.
   *
   * @tparam Bytes The argument width in bytes, 4 or 8.
   * @return The argument, zero extended.
   */
  template <size_t Bytes = sizeof(u32)>
  static REX_ALWAYS_INLINE constexpr u64 GetIntegerArgumentValue(const PPCContext& ctx, u8* base,
                                                                 size_t slot) noexcept {
    if constexpr (Bytes == sizeof(u64)) {
      if (slot < kIntegerRegisters) {
        return GetIntegerRegister(const_cast<PPCContext&>(ctx), slot).u64;
      }
      return *rex::memory::GuestPtr<be_u64*>(base, GetStackSlotAddress(ctx, slot));
    } else {
      if (slot < kIntegerRegisters) {
        return GetIntegerRegister(const_cast<PPCContext&>(ctx), slot).u32;
      }
      return *rex::memory::GuestPtr<be_u32*>(base, GetStackSlotAddress(ctx, slot) + 4);
    }
  }

  /**
   * Reads a float argument from its register or its stack slot.
   *
   * @param single True when the argument is a 4 byte float.
   * @return The argument widened to a double.
   */
  static REX_ALWAYS_INLINE f64 GetFloatArgumentValue(const PPCContext& ctx, u8* base,
                                                     const ArgPlace& arg, bool single) noexcept {
    if (arg.fpr >= 0) {
      return GetFloatRegister(const_cast<PPCContext&>(ctx), static_cast<size_t>(arg.fpr)).f64;
    }
    const u32 address = GetStackSlotAddress(ctx, arg.slot);
    if (single) {
      return std::bit_cast<f32>(
          static_cast<u32>(*rex::memory::GuestPtr<be_u32*>(base, address + 4)));
    }
    return std::bit_cast<f64>(static_cast<u64>(*rex::memory::GuestPtr<be_u64*>(base, address)));
  }

  /**
   * Writes an integer argument to its register or its stack slot.
   *
   * @tparam Bytes The argument width in bytes, 4 or 8.
   * @param value Value to write. A 4 byte value goes to the low word of a stack slot.
   */
  template <size_t Bytes = sizeof(u32)>
  static REX_ALWAYS_INLINE constexpr void SetIntegerArgumentValue(PPCContext& ctx, u8* base,
                                                                  size_t slot, u64 value) noexcept {
    if (slot < kIntegerRegisters) {
      GetIntegerRegister(ctx, slot).u64 = value;
      return;
    }
    if constexpr (Bytes == sizeof(u64)) {
      *rex::memory::GuestPtr<be_u64*>(base, GetStackSlotAddress(ctx, slot)) = value;
    } else {
      *rex::memory::GuestPtr<be_u32*>(base, GetStackSlotAddress(ctx, slot) + 4) =
          static_cast<u32>(value);
    }
  }

  /**
   * Writes a float argument to its register, and to its stack slot when its slot is past r10.
   *
   * @param single True when the argument is a 4 byte float.
   */
  static REX_ALWAYS_INLINE void SetFloatArgumentValue(PPCContext& ctx, u8* base,
                                                      const ArgPlace& arg, f64 value,
                                                      bool single) noexcept {
    if (arg.fpr >= 0) {
      GetFloatRegister(ctx, static_cast<size_t>(arg.fpr)).f64 = value;
      if (!arg.stack) {
        return;
      }
    }
    const u32 address = GetStackSlotAddress(ctx, arg.slot);
    if (single) {
      *rex::memory::GuestPtr<be_u32*>(base, address + 4) =
          std::bit_cast<u32>(static_cast<f32>(value));
    } else {
      *rex::memory::GuestPtr<be_u64*>(base, address) = std::bit_cast<u64>(value);
    }
  }

  /**
   * Reads a vector argument from its register or its 16 byte stack slot pair.
   *
   * @return The vector. Its stack image is the byte reversed register.
   */
  static REX_ALWAYS_INLINE PPCVRegister GetVectorArgumentValue(const PPCContext& ctx, u8* base,
                                                               const ArgPlace& arg) noexcept {
    if (arg.vr >= 0) {
      return GetVectorRegister(const_cast<PPCContext&>(ctx), static_cast<size_t>(arg.vr));
    }
    PPCVRegister result{};
    const u8* image = rex::memory::GuestPtr<const u8*>(base, GetStackSlotAddress(ctx, arg.slot));
    u64 hi, lo;
    std::memcpy(&hi, image, sizeof(u64));
    std::memcpy(&lo, image + sizeof(u64), sizeof(u64));
    result.u64[0] = std::byteswap(lo);
    result.u64[1] = std::byteswap(hi);
    return result;
  }

  /**
   * Writes a vector argument to its register or its 16 byte stack slot pair.
   *
   * @param value The vector, stored byte reversed in the stack image.
   */
  static REX_ALWAYS_INLINE void SetVectorArgumentValue(PPCContext& ctx, u8* base,
                                                       const ArgPlace& arg,
                                                       const PPCVRegister& value) noexcept {
    if (arg.vr >= 0) {
      GetVectorRegister(ctx, static_cast<size_t>(arg.vr)) = value;
      return;
    }
    u8* image = rex::memory::GuestPtr<u8*>(base, GetStackSlotAddress(ctx, arg.slot));
    const u64 hi = std::byteswap(value.u64[1]);
    const u64 lo = std::byteswap(value.u64[0]);
    std::memcpy(image, &hi, sizeof(u64));
    std::memcpy(image + sizeof(u64), &lo, sizeof(u64));
  }

  /** Reads a structure argument from its registers and stack slots. */
  template <ByValueType T>
  static REX_ALWAYS_INLINE T GetValue(PPCContext& ctx, u8* base, const ArgPlace& arg) noexcept {
    constexpr size_t kSize = kByValueSize<T>;
    u8 image[ByValueSlots(kSize) * sizeof(u64)]{};
    for (u32 k = 0; k < arg.slots; ++k) {
      const size_t slot = arg.slot + k;
      const u64 word = slot < kIntegerRegisters ? GetIntegerRegister(ctx, slot).u64
                                                : static_cast<u64>(*rex::memory::GuestPtr<be_u64*>(
                                                      base, GetStackSlotAddress(ctx, slot)));
      const u64 be_word =
          (std::endian::native == std::endian::little) ? std::byteswap(word) : word;
      std::memcpy(image + k * sizeof(u64), &be_word, sizeof(u64));
    }
    T result{};
    std::memcpy(&result.value, image + (IsRightJustified(kSize) ? sizeof(u64) - kSize : 0), kSize);
    return result;
  }

  /** Writes a structure argument to its registers and stack slots. */
  template <ByValueType T>
  static REX_ALWAYS_INLINE void SetByValueArgumentValue(PPCContext& ctx, u8* base,
                                                        const ArgPlace& arg,
                                                        const T& value) noexcept {
    constexpr size_t kSize = kByValueSize<T>;
    u8 image[ByValueSlots(kSize) * sizeof(u64)]{};
    std::memcpy(image + (IsRightJustified(kSize) ? sizeof(u64) - kSize : 0), &value.value, kSize);
    for (u32 k = 0; k < arg.slots; ++k) {
      u64 be_word = 0;
      std::memcpy(&be_word, image + k * sizeof(u64), sizeof(u64));
      const u64 word =
          (std::endian::native == std::endian::little) ? std::byteswap(be_word) : be_word;
      const size_t slot = arg.slot + k;
      if (slot < kIntegerRegisters) {
        GetIntegerRegister(ctx, slot).u64 = word;
      } else {
        *rex::memory::GuestPtr<be_u64*>(base, GetStackSlotAddress(ctx, slot)) = word;
      }
    }
  }

  /** Reads a big endian argument. */
  template <BigEndianType T>
  static REX_ALWAYS_INLINE constexpr T GetValue(PPCContext& ctx, u8* base,
                                                const ArgPlace& arg) noexcept {
    T result;
    result.value = static_cast<decltype(result.value)>(
        GetIntegerArgumentValue<sizeof(result.value)>(ctx, base, arg.slot));
    return result;
  }

  /**
   * Reads a mapped pointer argument.
   *
   * @return The mapped pointer, null when the argument is 0.
   */
  template <MappedPtrType T>
  static REX_ALWAYS_INLINE T GetValue(PPCContext& ctx, u8* base, const ArgPlace& arg) noexcept {
    return GetMappedPointerValue<T>(GetIntegerArgumentValue(ctx, base, arg.slot), base);
  }

  /**
   * Converts the value of an integer register to a mapped pointer.
   *
   * @param value Register value whose low 32 bits are the guest address.
   * @return The mapped pointer, null when the address is 0.
   */
  template <MappedPtrType T>
  static REX_ALWAYS_INLINE T GetMappedPointerValue(u64 value, u8* base) noexcept {
    using InnerT = memory::MappedPtrInnerType<T>::type;
    const u32 guest_addr = static_cast<u32>(value);
    if (guest_addr == 0) {
      return T(nullptr);
    }
    return T(rex::memory::GuestPtr<InnerT*>(base, guest_addr), guest_addr);
  }

  template <VectorType T>
  static REX_ALWAYS_INLINE T GetValue(PPCContext& ctx, u8* base, const ArgPlace& arg) noexcept {
    return GetVectorArgumentValue(ctx, base, arg);
  }

  /** Reads an integer or float argument. */
  template <PlainType T>
  static REX_ALWAYS_INLINE constexpr T GetValue(PPCContext& ctx, u8* base,
                                                const ArgPlace& arg) noexcept {
    if constexpr (is_float_v<T>) {
      return static_cast<T>(GetFloatArgumentValue(ctx, base, arg, std::is_same_v<T, f32>));
    } else {
      return static_cast<T>(GetIntegerArgumentValue<sizeof(T)>(ctx, base, arg.slot));
    }
  }

  /**
   * Reads a pointer argument.
   *
   * @return The host pointer, null when the argument is 0.
   */
  template <typename T>
    requires std::is_pointer_v<T>
  static REX_ALWAYS_INLINE constexpr T GetValue(PPCContext& ctx, u8* base,
                                                const ArgPlace& arg) noexcept {
    return GetPointerValue<T>(GetIntegerArgumentValue(ctx, base, arg.slot), base);
  }

  /**
   * Converts the value of an integer register to a host pointer.
   *
   * @param value Register value whose low 32 bits are the guest address.
   * @return The host pointer, null when the address is 0.
   */
  template <typename T>
    requires std::is_pointer_v<T>
  static REX_ALWAYS_INLINE constexpr T GetPointerValue(u64 value, u8* base) noexcept {
    const u32 guest_addr = static_cast<u32>(value);
    if (guest_addr == 0) {
      return nullptr;
    }
    return rex::memory::GuestPtr<T>(base, guest_addr);
  }

  /** Writes an argument of any supported type. */
  template <typename T>
  static REX_ALWAYS_INLINE constexpr void SetValue(PPCContext& ctx, u8* base, const ArgPlace& arg,
                                                   T value) noexcept {
    if constexpr (is_float_v<T>) {
      SetFloatArgumentValue(ctx, base, arg, value, std::is_same_v<T, f32>);
    } else if constexpr (VectorType<T>) {
      SetVectorArgumentValue(ctx, base, arg, value);
    } else if constexpr (ByValueType<T>) {
      SetByValueArgumentValue(ctx, base, arg, value);
    } else if constexpr (MappedPtrType<T>) {
      SetIntegerArgumentValue(ctx, base, arg.slot, value.GetGuestAddress());
    } else if constexpr (std::is_null_pointer_v<T>) {
      SetIntegerArgumentValue(ctx, base, arg.slot, 0);
    } else if constexpr (std::is_pointer_v<T>) {
      SetIntegerArgumentValue(
          ctx, base, arg.slot,
          rex::memory::HostPtrToGuest(base, reinterpret_cast<const void*>(value)));
    } else {
      SetIntegerArgumentValue<(sizeof(T) > sizeof(u32)) ? sizeof(u64) : sizeof(u32)>(
          ctx, base, arg.slot, value);
    }
  }
};

/** Reports whether a type is float or double. */
template <typename T>
constexpr bool IsFloatType() {
  return is_float_v<T>;
}

/**
 * Places an argument list by the guest calling convention, where a float takes the slot of an
 * integer register and a vector in a register takes no slot.
 *
 * @tparam Args The argument types in order.
 * @return A placement per argument.
 */
template <typename... Args>
constexpr std::array<ArgPlace, sizeof...(Args)> PlaceArgs() {
  std::array<ArgPlace, sizeof...(Args)> places{};
  if constexpr (sizeof...(Args) > 0) {
    constexpr u32 kIntegerRegisters = 8;
    constexpr u32 kFloatRegisters = 13;
    constexpr u32 kVectorRegisters = 13;
    u32 slot = 0;
    u32 float_register = 0;
    u32 vector_register = 0;
    size_t index = 0;
    (
        [&]<typename T>() {
          ArgPlace place;
          place.slot = slot;
          place.slots = 1;
          if constexpr (VectorType<T>) {
            if (vector_register < kVectorRegisters) {
              place.vr = static_cast<i32>(vector_register);
              place.slots = 0;
            } else {
              const u32 first = (std::max(slot, kIntegerRegisters) + 1) & ~1u;
              place.slot = first;
              place.slots = 2;
              place.stack = true;
              slot = first + place.slots;
            }
            ++vector_register;
            places[index++] = place;
            return;
          } else if constexpr (ByValueType<T>) {
            place.slots = ByValueSlots(kByValueSize<T>);
            if (slot < kIntegerRegisters) {
              place.gpr = static_cast<i32>(slot);
            }
            place.stack = slot + place.slots > kIntegerRegisters;
            slot += place.slots;
            places[index++] = place;
            return;
          } else if constexpr (IsFloatType<std::remove_cvref_t<T>>()) {
            if (float_register < kFloatRegisters) {
              place.fpr = static_cast<i32>(float_register);
            }
            place.stack = slot >= kIntegerRegisters || place.fpr < 0;
            ++float_register;
          } else {
            if (slot < kIntegerRegisters) {
              place.gpr = static_cast<i32>(slot);
            }
            place.stack = slot >= kIntegerRegisters;
          }
          ++slot;
          places[index++] = place;
        }.template operator()<Args>(),
        ...);
  }
  return places;
}

/** Places each argument of a function signature by the guest calling convention. */
template <typename R, typename... Args>
constexpr auto PlaceSignatureArgs(R (*)(Args...)) {
  if constexpr (HiddenReturnType<R>) {
    const auto all = PlaceArgs<u32, Args...>();
    std::array<ArgPlace, sizeof...(Args)> places{};
    for (size_t i = 0; i < sizeof...(Args); ++i) {
      places[i] = all[i + 1];
    }
    return places;
  } else {
    return PlaceArgs<Args...>();
  }
}

/** Places each argument of a function by the guest calling convention. */
template <auto Func>
constexpr auto PlaceFunctionArgs() {
  return PlaceSignatureArgs(Func);
}

/** Holds the place of one argument of a function. */
template <auto Func, size_t I>
struct ArgPlaceT {
  static constexpr ArgPlace value = PlaceFunctionArgs<Func>()[I];
};

/** Ends the recursion over the arguments read into host values. */
template <auto Func, int I = 0, typename... TArgs>
  requires(I >= sizeof...(TArgs))
void TranslateArgsToHost([[maybe_unused]] PPCContext& ctx, [[maybe_unused]] u8* base,
                         [[maybe_unused]] std::tuple<TArgs...>&) noexcept {}

/** Reads argument I and every later one from the register file into a tuple. */
template <auto Func, int I = 0, typename... TArgs>
  requires(I < sizeof...(TArgs))
void TranslateArgsToHost(PPCContext& ctx, u8* base, std::tuple<TArgs...>& tpl) noexcept {
  using T = std::tuple_element_t<I, std::remove_reference_t<decltype(tpl)>>;
  std::get<I>(tpl) = ArgTranslator::GetValue<T>(ctx, base, ArgPlaceT<Func, I>::value);
  TranslateArgsToHost<Func, I + 1>(ctx, base, tpl);
}

/** Writes every argument from a tuple into the register file and stack image. */
template <typename... TArgs, size_t... I>
REX_ALWAYS_INLINE void TranslateArgsToGuestIndexed(PPCContext& ctx, u8* base,
                                                   const std::tuple<TArgs...>& tpl,
                                                   std::index_sequence<I...>) noexcept {
  constexpr auto kPlaces = PlaceArgs<TArgs...>();
  (ArgTranslator::SetValue<TArgs>(ctx, base, kPlaces[I], std::get<I>(tpl)), ...);
}

/** Ends the recursion over the arguments written as guest values. */
template <int I = 0, typename... TArgs>
  requires(I >= sizeof...(TArgs))
void TranslateArgsToGuest([[maybe_unused]] PPCContext& ctx, [[maybe_unused]] u8* base,
                          [[maybe_unused]] std::tuple<TArgs...>&) noexcept {}

/** Writes argument I and every later one from a tuple into the register file and stack image. */
template <int I = 0, typename... TArgs>
  requires(I < sizeof...(TArgs))
void TranslateArgsToGuest(PPCContext& ctx, u8* base, std::tuple<TArgs...>& tpl) noexcept {
  if constexpr (I == 0) {
    TranslateArgsToGuestIndexed(ctx, base, tpl, std::index_sequence_for<TArgs...>{});
  } else {
    using T = std::tuple_element_t<I, std::remove_reference_t<decltype(tpl)>>;
    ArgTranslator::SetValue<T>(ctx, base, PlaceArgs<TArgs...>()[I], std::get<I>(tpl));
    TranslateArgsToGuest<I + 1>(ctx, base, tpl);
  }
}

/** Writes a structure to guest memory in guest layout, a vector byte reversed. */
template <ByValueType T>
REX_ALWAYS_INLINE void StoreByValue(u8* base, u32 address, const T& value) {
  u8* destination = rex::memory::GuestPtr<u8*>(base, address);
  if constexpr (std::is_same_v<std::remove_cvref_t<decltype(value.value)>, PPCVRegister>) {
    const u64 hi = std::byteswap(value.value.u64[1]);
    const u64 lo = std::byteswap(value.value.u64[0]);
    std::memcpy(destination, &hi, sizeof(u64));
    std::memcpy(destination + sizeof(u64), &lo, sizeof(u64));
  } else {
    std::memcpy(destination, &value.value, sizeof(value.value));
  }
}

/**
 * Packs a structure of at most 8 bytes into the register image a function returns in r3.
 *
 * @return The register value, right justified when the size is a power of 2 under 8, else left
 *         justified.
 */
template <ByValueType T>
REX_ALWAYS_INLINE u64 ByValueToWord(const T& value) {
  constexpr size_t kSize = kByValueSize<T>;
  u8 image[sizeof(u64)]{};
  std::memcpy(image + (IsRightJustified(kSize) ? sizeof(u64) - kSize : 0), &value.value, kSize);
  u64 be_word = 0;
  std::memcpy(&be_word, image, sizeof(u64));
  return (std::endian::native == std::endian::little) ? std::byteswap(be_word) : be_word;
}

/** Unpacks a structure of at most 8 bytes from the register image a function returns in r3. */
template <ByValueType T>
REX_ALWAYS_INLINE T ByValueFromWord(u64 word) {
  constexpr size_t kSize = kByValueSize<T>;
  const u64 be_word = (std::endian::native == std::endian::little) ? std::byteswap(word) : word;
  u8 image[sizeof(u64)];
  std::memcpy(image, &be_word, sizeof(u64));
  T result{};
  std::memcpy(&result.value, image + (IsRightJustified(kSize) ? sizeof(u64) - kSize : 0), kSize);
  return result;
}

/** Reads a structure from guest memory in guest layout, a vector byte reversed. */
template <ByValueType T>
REX_ALWAYS_INLINE T LoadByValue(u8* base, u32 address) {
  const u8* source = rex::memory::GuestPtr<const u8*>(base, address);
  T result{};
  if constexpr (std::is_same_v<std::remove_cvref_t<decltype(result.value)>, PPCVRegister>) {
    u64 hi, lo;
    std::memcpy(&hi, source, sizeof(u64));
    std::memcpy(&lo, source + sizeof(u64), sizeof(u64));
    result.value.u64[0] = std::byteswap(lo);
    result.value.u64[1] = std::byteswap(hi);
  } else {
    std::memcpy(&result.value, source, sizeof(result.value));
  }
  return result;
}

/**
 * Writes the result of a native C++ function to the registers a guest caller reads.
 *
 * @param hidden_pointer The result pointer the caller passed in r3, used by a hidden return.
 */
template <typename RetT>
REX_ALWAYS_INLINE void StoreHostResult(PPCContext& ctx, u8* base, u32 hidden_pointer,
                                       const RetT& value) {
  if constexpr (std::is_pointer<RetT>()) {
    ctx.r3.u64 = rex::memory::HostPtrToGuest(base, reinterpret_cast<const void*>(value));
  } else if constexpr (is_float_v<RetT>) {
    ctx.f1.f64 = value;
  } else if constexpr (VectorType<RetT>) {
    ctx.v1 = value;
  } else if constexpr (HiddenReturnType<RetT>) {
    StoreByValue(base, hidden_pointer, value);
    ctx.r3.u64 = hidden_pointer;
  } else if constexpr (ByValueType<RetT>) {
    ctx.r3.u64 = ByValueToWord(value);
  } else {
    ctx.r3.u64 = static_cast<u64>(value);
  }
}

namespace detail {

/** Out-of-line cold throw path for thread stop requests so hot thunks stay compact. */
[[noreturn]] REX_NOINLINE REX_COLD inline void ThrowThreadStop() {
  std::atomic_thread_fence(std::memory_order_acquire);
  throw rex::ThreadStop{};
}

/** Fast stop check: relaxed load on the hot unstopped path, acquire fence before throwing. */
REX_ALWAYS_INLINE void CheckStopRequested(const std::atomic<bool>* stop) {
  if (stop && stop->load(std::memory_order_relaxed)) [[unlikely]] {
    ThrowThreadStop();
  }
}

#if !REX_PLATFORM_WIN32
#if defined(__clang__) || defined(__GNUC__)
#define REX_DETAIL_HIDDEN __attribute__((visibility("hidden")))
#else
#define REX_DETAIL_HIDDEN
#endif

REX_NOINLINE REX_COLD REX_PRESERVE_ALL REX_DETAIL_HIDDEN inline u32* InitSEHHostDepthPtr() noexcept {
  return &rex::platform::GetSEHThreadState().host_depth;
}

REX_ALWAYS_INLINE REX_DETAIL_HIDDEN u32* GetCachedSEHHostDepthPtr() noexcept {
  static thread_local u32* cached = nullptr;
  u32* ptr = cached;
  if (!ptr) [[unlikely]] {
    ptr = InitSEHHostDepthPtr();
    cached = ptr;
  }
  return ptr;
}
#undef REX_DETAIL_HIDDEN

/**
 * Counts a host frame on POSIX using a single per-thread cached pointer across entry and exit,
 * avoiding two cross-library GetSEHThreadState() calls per guest-to-host call.
 */
class HostCallDepthGuard : public rex::NonCopyable {
 public:
  REX_ALWAYS_INLINE HostCallDepthGuard() noexcept : host_depth_(GetCachedSEHHostDepthPtr()) {
    ++(*host_depth_);
    std::atomic_signal_fence(std::memory_order_acq_rel);
  }

  REX_ALWAYS_INLINE ~HostCallDepthGuard() noexcept {
    std::atomic_signal_fence(std::memory_order_acq_rel);
    --(*host_depth_);
  }

 private:
  u32* host_depth_;
};
#endif

template <auto Func, typename... TArgs, size_t... I>
REX_ALWAYS_INLINE decltype(auto) InvokeHostFunction(PPCContext& REX_RESTRICT ctx, u8* base,
                                                    std::tuple<TArgs...>*,
                                                    std::index_sequence<I...>) {
  constexpr auto kPlaces = PlaceFunctionArgs<Func>();
  return Func(ArgTranslator::GetValue<TArgs>(ctx, base, kPlaces[I])...);
}

template <auto Func, bool StopAtEntry = true>
REX_ALWAYS_INLINE void GuestToHostThunkImpl(PPCContext& REX_RESTRICT ctx, u8* base) {
  using ArgsTuple = decltype(FunctionArgs(Func));
  using RetT = decltype(std::apply(Func, FunctionArgs(Func)));

  CheckHookContext(ctx, __PRETTY_FUNCTION__);
  if constexpr (StopAtEntry) {
    CheckStopRequested(ctx.stop_requested);
  }
  {
    const rex::platform::HostCodeScope host_code;
#if !REX_PLATFORM_WIN32
    const HostCallDepthGuard host_call_depth;
#endif
    if constexpr (std::is_same_v<RetT, void>) {
      InvokeHostFunction<Func>(ctx, base, static_cast<ArgsTuple*>(nullptr),
                               std::make_index_sequence<std::tuple_size_v<ArgsTuple>>{});
    } else if constexpr (HiddenReturnType<RetT>) {
      const u32 hidden_pointer = ctx.r3.u32;
      auto v = InvokeHostFunction<Func>(ctx, base, static_cast<ArgsTuple*>(nullptr),
                                        std::make_index_sequence<std::tuple_size_v<ArgsTuple>>{});
      asm volatile("" ::: "memory");
      StoreHostResult(ctx, base, hidden_pointer, v);
    } else {
      auto v = InvokeHostFunction<Func>(ctx, base, static_cast<ArgsTuple*>(nullptr),
                                        std::make_index_sequence<std::tuple_size_v<ArgsTuple>>{});
      asm volatile("" ::: "memory");
      StoreHostResult(ctx, base, 0, v);
    }
  }
  CheckStopRequested(ctx.stop_requested);
}

}  // namespace detail

/**
 * Calls a native function with arguments read from the register file.
 *
 * @tparam StopAtEntry False to skip the stop check before the call, for a release that must
 *         finish.
 */
template <auto Func, bool StopAtEntry = true>
REX_NOINLINE void GuestToHostThunk(PPCContext& REX_RESTRICT ctx, u8* base) {
  detail::GuestToHostThunkImpl<Func, StopAtEntry>(ctx, base);
}

/** Bytes under r1 a leaf guest function may use without moving r1. */
inline constexpr u32 kRedZone = 1344;

/** Minimum frame of a guest function that calls others, 10 double words. */
inline constexpr u32 kLinkageSize = 0x50;

/** Return address a call from host code leaves in lr. */
inline constexpr u32 kHostReturnAddress = 0xBCBCBCBC;

/** Returns the stack limit of the running thread, 0 when r13 is unset. */
inline u32 GetStackLimit(PPCContext& ctx, u8* base) {
  if (ctx.r13.u32 == 0)
    return 0;
  u32 raw;
  std::memcpy(&raw, rex::memory::GuestPtr(base, ctx.r13.u32 + 0x74), sizeof(raw));
  return std::byteswap(raw);
}

/**
 * Aborts when a new r1 would fall below the stack limit of the thread.
 *
 * @param ctx The register file, r1 still at its current value.
 * @param new_r1 The r1 the caller is about to set.
 */
inline void stack_bounds_check(PPCContext& ctx, u8* base, u32 new_r1) {
  const u32 limit = GetStackLimit(ctx, base);
  if (limit == 0) {
    return;
  }
  const u32 stack_base = *rex::memory::GuestPtr<be_u32*>(base, ctx.r13.u32 + 0x70);
  if (ctx.r1.u32 > limit && ctx.r1.u32 <= stack_base) {
    REXCPU_CHECK(new_r1 > limit, "PPC stack overflow, r1 ({:#x}) below stack_end_ptr ({:#x})",
                 new_r1, limit);
  }
}

/**
 * Returns a 16 byte aligned r1 under the current one, aborting on a wrap or a stack limit crossing.
 *
 * @param base The guest memory base, null when no thread state is bound.
 * @param size The bytes the frame needs.
 */
inline u32 FrameBelow(PPCContext& ctx, u8* base, u32 size) {
  const u32 r1 = ctx.r1.u32;
  REXCPU_CHECK(size <= r1, "PPC stack underflow, r1 ({:#x}) below a {:#x} byte frame", r1, size);
  const u32 new_r1 = (r1 - size) & ~0xFu;
  if (base) {
    stack_bounds_check(ctx, base, new_r1);
  }
  return new_r1;
}

/**
 * Opens a call frame under r1 for a call from host code into recompiled code.
 *
 * @param stack_bytes The stack argument bytes the call needs.
 * @return The caller's r1.
 */
inline u32 OpenCallFrame(PPCContext& ctx, u8* base, u32 stack_bytes) {
  const u32 caller_r1 = ctx.r1.u32;
  ctx.r1.u64 = FrameBelow(ctx, base, kLinkageSize + stack_bytes);
  *rex::memory::GuestPtr<be_u32*>(base, ctx.r1.u32) = caller_r1;
  ctx.lr = kHostReturnAddress;
  return caller_r1;
}

/**
 * Returns the stack argument bytes a call with these argument types needs. The count is 8 bytes per
 * argument slot past slot 8.
 */
template <typename... Args>
constexpr u32 GetStackArgumentBytes() {
  u32 end = 0;
  for (const ArgPlace& place : PlaceArgs<Args...>()) {
    end = std::max(end, place.slot + place.slots);
  }
  return end > 8 ? (end - 8) * 8 : 0;
}

/**
 * Returns the call frame bytes the result of a hidden return call needs, 0 when R is not returned
 * through a pointer.
 */
template <typename R>
constexpr u32 HiddenReturnBytes() {
  if constexpr (HiddenReturnType<R>) {
    return (static_cast<u32>(kByValueSize<R>) + 15) & ~15u;
  } else {
    return 0;
  }
}

/**
 * Reads the result a guest function left in its result registers.
 *
 * @param result_storage The guest address of the hidden return storage, used by a hidden return.
 */
template <typename R>
R LoadGuestResult([[maybe_unused]] u8* base, [[maybe_unused]] const PPCRegister& r3,
                  [[maybe_unused]] const PPCRegister& f1, [[maybe_unused]] const PPCVRegister& v1,
                  [[maybe_unused]] u32 result_storage) {
  if constexpr (std::is_void_v<R>) {
    return;
  } else if constexpr (std::is_pointer_v<R>) {
    return r3.u32 ? rex::memory::GuestPtr<R>(base, r3.u32) : nullptr;
  } else if constexpr (is_float_v<R>) {
    return static_cast<R>(f1.f64);
  } else if constexpr (VectorType<R>) {
    return v1;
  } else if constexpr (HiddenReturnType<R>) {
    return LoadByValue<R>(base, result_storage);
  } else if constexpr (ByValueType<R>) {
    return ByValueFromWord<R>(r3.u64);
  } else {
    return static_cast<R>(r3.u64);
  }
}

/**
 * Calls recompiled code on the thread's register file by the guest calling convention.
 *
 * @tparam R The return type, read from r3 or f1.
 * @param ctx The register file of the calling thread.
 */
template <typename R, typename... Args>
R Call(PPCContext& ctx, u8* base, PPCFunc& fn, Args... args) {
  const PPCContext saved = ctx;
  constexpr bool kHidden = HiddenReturnType<R>;
  u32 result_storage = 0;
  auto tpl = [&] {
    if constexpr (kHidden) {
      return std::make_tuple(u32{0}, args...);
    } else {
      return std::make_tuple(args...);
    }
  }();
  constexpr u32 kStackBytes =
      ((kHidden ? GetStackArgumentBytes<u32, Args...>() : GetStackArgumentBytes<Args...>()) + 15) &
      ~15u;
  constexpr u32 kStorageBytes = HiddenReturnBytes<R>();
  OpenCallFrame(ctx, base, kStackBytes + kStorageBytes);
  if constexpr (kHidden) {
    result_storage = ctx.r1.u32 + kLinkageSize + kStackBytes;
    std::get<0>(tpl) = result_storage;
  }
  TranslateArgsToGuest(ctx, base, tpl);
  {
    const rex::platform::GameCodeScope game_code;
    fn(ctx, base);
  }
  const PPCRegister r3 = ctx.r3;
  const PPCRegister f1 = ctx.f1;
  const PPCVRegister v1 = ctx.v1;
  const PPCFPSCRRegister fpscr = ctx.fpscr;
  ctx = saved;
  ctx.fpscr = fpscr;
  return LoadGuestResult<R>(base, r3, f1, v1, result_storage);
}

/**
 * Calls recompiled code on the calling thread's register file.
 *
 * @tparam TArgs The argument types, deduced from argv.
 */
template <typename T, typename... TArgs>
T HostToGuestCall(PPCFunc* func, TArgs&&... argv) {
  const BoundThread bound = GetBoundThread();
  REX_ASSERT(bound.ctx && func, "HostToGuestCall needs a bound thread state and a function");
  return Call<T>(*bound.ctx, bound.base, *func, std::forward<TArgs>(argv)...);
}

}  // namespace rex::ppc

/** Size of the loaded image name buffer, 255 characters plus NUL. */
constexpr size_t kExLoadedImageNameSize = 255 + 1;

namespace rex::ppc {

/** Typed callable for a recompiled function. */
template <typename S>
struct ImportFunction;

/** Typed callable for the signature R(Args...). */
template <typename R, typename... Args>
struct ImportFunction<R(Args...)> {
  PPCFunc& fn;

  /** Calls the function on a given context. */
  R operator()(PPCContext& ctx, u8* base, Args... args) const {
    return Call<R>(ctx, base, fn, args...);
  }

  /** Calls the function on the current thread's context. */
  R operator()(Args... args) const {
    const BoundThread bound = GetBoundThread();
    return Call<R>(*bound.ctx, bound.base, fn, args...);
  }
};

}  // namespace rex::ppc
