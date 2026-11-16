// SPDX-License-Identifier: 0BSD
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace rex::system::join_code {

inline constexpr uint8_t kVersion = 2;
inline constexpr size_t kLength = 8;
inline constexpr char kAlphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

enum class Result { kOk, kLength, kCharacter, kChecksum };

inline uint8_t Crc8(const uint8_t* data, size_t size, uint8_t crc = 0) {
  for (size_t i = 0; i < size; ++i) {
    crc ^= data[i];
    for (int bit = 0; bit < 8; ++bit) {
      crc = (crc & 0x80) ? uint8_t((crc << 1) ^ 0x1D) : uint8_t(crc << 1);
    }
  }
  return crc;
}

inline uint8_t Check(uint32_t ip, uint8_t version = kVersion) {
  const uint8_t salt[4] = {'B', 'Z', 'N', version};
  uint8_t crc = Crc8(salt, sizeof(salt), 0xFF);
  const uint8_t address[4] = {uint8_t(ip >> 24), uint8_t(ip >> 16), uint8_t(ip >> 8),
                              uint8_t(ip)};
  return Crc8(address, sizeof(address), crc);
}

inline std::string Plain(uint32_t ip, uint8_t version = kVersion) {
  uint64_t value = (uint64_t(ip) << 8) | Check(ip, version);
  std::string text(kLength, '0');
  for (size_t i = 0; i < kLength; ++i) {
    text[kLength - 1 - i] = kAlphabet[value & 31];
    value >>= 5;
  }
  return text;
}

inline std::string Make(uint32_t ip, uint8_t version = kVersion) {
  std::string text = Plain(ip, version);
  text.insert(4, 1, '-');
  return text;
}

inline int Digit(char c) {
  switch (c) {
    case 'o':
    case 'O':
      return 0;
    case 'i':
    case 'I':
    case 'l':
    case 'L':
      return 1;
    default:
      break;
  }
  if (c >= 'a' && c <= 'z') {
    c = char(c - 'a' + 'A');
  }
  for (int i = 0; i < 32; ++i) {
    if (kAlphabet[i] == c) {
      return i;
    }
  }
  return -1;
}

inline Result Read(std::string_view text, uint32_t* ip) {
  uint64_t value = 0;
  size_t digits = 0;
  for (char c : text) {
    if (c == '-' || c == ' ' || c == '\t') {
      continue;
    }
    const int digit = Digit(c);
    if (digit < 0) {
      return Result::kCharacter;
    }
    ++digits;
    if (digits > kLength) {
      return Result::kLength;
    }
    value = (value << 5) | uint32_t(digit);
  }
  if (digits != kLength) {
    return Result::kLength;
  }
  const uint32_t address = uint32_t(value >> 8);
  if (uint8_t(value) != Check(address)) {
    return Result::kChecksum;
  }
  if (ip) {
    *ip = address;
  }
  return Result::kOk;
}

inline const char* Describe(Result result) {
  switch (result) {
    case Result::kOk:
      return "Valid join code";
    case Result::kLength:
      return "A join code has 8 letters and digits";
    case Result::kCharacter:
      return "Use only letters and digits (no U)";
    case Result::kChecksum:
      return "Check for a typo or a different game version";
  }
  return "Invalid join code";
}

}  // namespace rex::system::join_code
