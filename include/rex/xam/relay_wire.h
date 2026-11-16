// SPDX-License-Identifier: 0BSD
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace rex::system::relay_wire {

inline constexpr uint8_t kMagic = 0x42;
inline constexpr uint8_t kVersion = 1;
inline constexpr size_t kHeaderSize = 10;
inline constexpr size_t kMaxPacketSize = 256;
inline constexpr size_t kMaxEndpoints = 4;
inline constexpr char kTopicRoot[] = "bo2zmnx/1/";

struct Endpoint {
  uint16_t local_port = 0;
  uint32_t ip = 0;
  uint16_t port = 0;
  uint8_t flags = 0;
  bool operator==(const Endpoint&) const = default;
};

struct Message {
  uint8_t role = 0;
  uint64_t session = 0;
  uint32_t public_ip = 0;
  uint8_t count = 0;
  std::array<Endpoint, kMaxEndpoints> endpoints{};
  bool operator==(const Message&) const = default;
};

inline constexpr uint64_t Mix(uint64_t x) {
  x += 0x9E3779B97F4A7C15ull;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  return x ^ (x >> 31);
}

inline uint64_t Hash64(std::string_view text) {
  uint64_t hash = 0xCBF29CE484222325ull;
  for (unsigned char c : text) {
    hash = (hash ^ c) * 0x100000001B3ull;
  }
  return Mix(hash);
}

inline std::string Hex64(uint64_t value) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string text(16, '0');
  for (size_t i = 0; i < 16; ++i) {
    text[15 - i] = digits[value & 15];
    value >>= 4;
  }
  return text;
}

inline std::string Topic(std::string_view plain_code) {
  return kTopicRoot + Hex64(Hash64("bo2zmnx topic|" + std::string(plain_code)));
}

inline std::string HostTopic(std::string_view plain_code) {
  return Topic(plain_code) + "/host";
}

inline std::string JoinTopic(std::string_view plain_code) {
  return Topic(plain_code) + "/join";
}

inline void Crypt(uint8_t* data, size_t size, std::string_view plain_code, uint64_t nonce) {
  const uint64_t seed = Hash64("bo2zmnx key|" + std::string(plain_code)) ^ Mix(nonce);
  for (size_t i = 0; i < size; ++i) {
    if ((i & 7) == 0) {
      const uint64_t word = Mix(seed + (i / 8) * 0xD1B54A32D192ED03ull);
      for (size_t j = 0; j < 8 && i + j < size; ++j) {
        data[i + j] ^= uint8_t(word >> (8 * j));
      }
    }
  }
}

inline void Append16(std::vector<uint8_t>& out, uint16_t value) {
  out.push_back(uint8_t(value >> 8));
  out.push_back(uint8_t(value));
}

inline void Append32(std::vector<uint8_t>& out, uint32_t value) {
  out.push_back(uint8_t(value >> 24));
  out.push_back(uint8_t(value >> 16));
  out.push_back(uint8_t(value >> 8));
  out.push_back(uint8_t(value));
}

inline void Append64(std::vector<uint8_t>& out, uint64_t value) {
  Append32(out, uint32_t(value >> 32));
  Append32(out, uint32_t(value));
}

inline uint16_t Read16(const uint8_t* data) {
  return uint16_t((uint16_t(data[0]) << 8) | data[1]);
}

inline uint32_t Read32(const uint8_t* data) {
  return (uint32_t(data[0]) << 24) | (uint32_t(data[1]) << 16) |
         (uint32_t(data[2]) << 8) | data[3];
}

inline uint64_t Read64(const uint8_t* data) {
  return (uint64_t(Read32(data)) << 32) | Read32(data + 4);
}

inline uint32_t BodyCheck(std::string_view plain_code, const uint8_t* body, size_t size) {
  std::string input = "bo2zmnx check|" + std::string(plain_code);
  input.append(reinterpret_cast<const char*>(body), size);
  return uint32_t(Hash64(input));
}

inline std::vector<uint8_t> Encode(const Message& message, std::string_view plain_code,
                                   uint64_t nonce) {
  if ((message.role != 1 && message.role != 2) || message.count > kMaxEndpoints) {
    return {};
  }
  std::vector<uint8_t> out;
  out.reserve(kHeaderSize + 18 + 9 * message.count);
  out.push_back(kMagic);
  out.push_back(kVersion);
  Append64(out, nonce);
  const size_t body_offset = out.size();
  out.push_back(message.role);
  Append64(out, message.session);
  Append32(out, message.public_ip);
  out.push_back(message.count);
  for (size_t i = 0; i < message.count; ++i) {
    const Endpoint& endpoint = message.endpoints[i];
    Append16(out, endpoint.local_port);
    Append32(out, endpoint.ip);
    Append16(out, endpoint.port);
    out.push_back(endpoint.flags);
  }
  Append32(out, BodyCheck(plain_code, out.data() + body_offset, out.size() - body_offset));
  Crypt(out.data() + body_offset, out.size() - body_offset, plain_code, nonce);
  return out;
}

inline std::optional<Message> Decode(const uint8_t* data, size_t size,
                                     std::string_view plain_code) {
  if (!data || size < kHeaderSize + 18 || size > kMaxPacketSize) {
    return std::nullopt;
  }
  if (data[0] != kMagic || data[1] != kVersion) {
    return std::nullopt;
  }
  const uint64_t nonce = Read64(data + 2);
  std::vector<uint8_t> body(data + kHeaderSize, data + size);
  Crypt(body.data(), body.size(), plain_code, nonce);
  const uint8_t count = body[13];
  if (count > kMaxEndpoints || body.size() != 18 + 9 * size_t(count)) {
    return std::nullopt;
  }
  const size_t check_offset = body.size() - 4;
  if (Read32(body.data() + check_offset) != BodyCheck(plain_code, body.data(), check_offset)) {
    return std::nullopt;
  }
  Message message;
  message.role = body[0];
  if (message.role != 1 && message.role != 2) {
    return std::nullopt;
  }
  message.session = Read64(body.data() + 1);
  message.public_ip = Read32(body.data() + 9);
  message.count = count;
  size_t offset = 14;
  for (size_t i = 0; i < count; ++i, offset += 9) {
    Endpoint& endpoint = message.endpoints[i];
    endpoint.local_port = Read16(body.data() + offset);
    endpoint.ip = Read32(body.data() + offset + 2);
    endpoint.port = Read16(body.data() + offset + 6);
    endpoint.flags = body[offset + 8];
  }
  return message;
}

inline std::optional<Message> Decode(const std::vector<uint8_t>& data,
                                     std::string_view plain_code) {
  return Decode(data.data(), data.size(), plain_code);
}

}  // namespace rex::system::relay_wire
