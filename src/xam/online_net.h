// SPDX-License-Identifier: 0BSD
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <rex/xam/relay_wire.h>

namespace rex::xam::online::net {

inline constexpr uint32_t kStunCookie = 0x2112A442u;
inline constexpr size_t kStunHeaderSize = 20;
inline constexpr size_t kMqttMaxPacketSize = 65536;

struct StunMapping {
  uint32_t ip = 0;
  uint16_t port = 0;
};

inline std::array<uint8_t, kStunHeaderSize> StunRequest(
    const std::array<uint8_t, 12>& transaction) {
  std::array<uint8_t, kStunHeaderSize> request{};
  request[0] = 0x00;
  request[1] = 0x01;
  request[4] = 0x21;
  request[5] = 0x12;
  request[6] = 0xA4;
  request[7] = 0x42;
  std::copy(transaction.begin(), transaction.end(), request.begin() + 8);
  return request;
}

inline bool StunTransactionMatches(const uint8_t* data, size_t size,
                                   const std::array<uint8_t, 12>& transaction) {
  return data && size >= kStunHeaderSize && data[4] == 0x21 && data[5] == 0x12 &&
         data[6] == 0xA4 && data[7] == 0x42 &&
         std::equal(transaction.begin(), transaction.end(), data + 8);
}

inline std::optional<StunMapping> ParseStunResponse(
    const uint8_t* data, size_t size, const std::array<uint8_t, 12>& transaction) {
  if (!StunTransactionMatches(data, size, transaction) || data[0] != 0x01 || data[1] != 0x01) {
    return std::nullopt;
  }
  const size_t declared = size_t(relay_wire::Read16(data + 2)) + kStunHeaderSize;
  const size_t end = std::min(declared, size);
  std::optional<StunMapping> mapped;
  std::optional<StunMapping> xor_mapped;
  size_t offset = kStunHeaderSize;
  while (offset + 4 <= end) {
    const uint16_t type = relay_wire::Read16(data + offset);
    const size_t length = relay_wire::Read16(data + offset + 2);
    offset += 4;
    if (offset + length > end) {
      break;
    }
    if (length >= 8 && data[offset + 1] == 0x01) {
      StunMapping value;
      value.port = relay_wire::Read16(data + offset + 2);
      value.ip = relay_wire::Read32(data + offset + 4);
      if (type == 0x0020) {
        value.port ^= 0x2112;
        value.ip ^= kStunCookie;
        xor_mapped = value;
      } else if (type == 0x0001) {
        mapped = value;
      }
    }
    offset += (length + 3) & ~size_t(3);
  }
  return xor_mapped ? xor_mapped : mapped;
}

inline void MqttLength(std::vector<uint8_t>& out, size_t length) {
  do {
    uint8_t byte = length % 128;
    length /= 128;
    if (length) {
      byte |= 0x80;
    }
    out.push_back(byte);
  } while (length);
}

inline void MqttString(std::vector<uint8_t>& out, std::string_view text) {
  relay_wire::Append16(out, uint16_t(text.size()));
  out.insert(out.end(), text.begin(), text.end());
}

inline std::vector<uint8_t> MqttPacket(uint8_t type_and_flags, const std::vector<uint8_t>& body) {
  std::vector<uint8_t> out = {type_and_flags};
  MqttLength(out, body.size());
  out.insert(out.end(), body.begin(), body.end());
  return out;
}

inline std::vector<uint8_t> MqttConnect(std::string_view client_id,
                                        std::string_view will_topic = {}) {
  std::vector<uint8_t> body;
  MqttString(body, "MQTT");
  body.push_back(4);
  body.push_back(will_topic.empty() ? 0x02 : 0x26);
  relay_wire::Append16(body, 30);
  MqttString(body, client_id);
  if (!will_topic.empty()) {
    MqttString(body, will_topic);
    relay_wire::Append16(body, 0);
  }
  return MqttPacket(0x10, body);
}

inline std::vector<uint8_t> MqttSubscribe(uint16_t packet_id, std::string_view topic) {
  std::vector<uint8_t> body;
  relay_wire::Append16(body, packet_id);
  MqttString(body, topic);
  body.push_back(0);
  return MqttPacket(0x82, body);
}

inline std::vector<uint8_t> MqttPublish(std::string_view topic, const uint8_t* payload,
                                        size_t payload_size, bool retain) {
  std::vector<uint8_t> body;
  MqttString(body, topic);
  if (payload_size) {
    body.insert(body.end(), payload, payload + payload_size);
  }
  return MqttPacket(retain ? 0x31 : 0x30, body);
}

inline std::vector<uint8_t> MqttPublish(std::string_view topic,
                                        const std::vector<uint8_t>& payload, bool retain) {
  return MqttPublish(topic, payload.data(), payload.size(), retain);
}

inline std::vector<uint8_t> MqttPing() {
  return {0xC0, 0x00};
}

inline std::vector<uint8_t> MqttDisconnect() {
  return {0xE0, 0x00};
}

struct MqttPacketView {
  uint8_t type = 0;
  uint8_t flags = 0;
  const uint8_t* body = nullptr;
  size_t body_size = 0;
};

// Returns bytes consumed, zero for an incomplete packet, and -1 for malformed input.
inline int MqttParse(const uint8_t* data, size_t size, MqttPacketView* packet) {
  if (!size) {
    return 0;
  }
  size_t multiplier = 1;
  size_t remaining = 0;
  size_t offset = 1;
  uint8_t encoded = 0;
  for (int count = 0; count < 4; ++count) {
    if (offset >= size) {
      return 0;
    }
    encoded = data[offset++];
    remaining += (encoded & 127) * multiplier;
    if (!(encoded & 128)) {
      if (remaining > kMqttMaxPacketSize) {
        return -1;
      }
      if (size - offset < remaining) {
        return 0;
      }
      if (packet) {
        packet->type = data[0] >> 4;
        packet->flags = data[0] & 15;
        packet->body = data + offset;
        packet->body_size = remaining;
      }
      return int(offset + remaining);
    }
    multiplier *= 128;
  }
  return -1;
}

}  // namespace rex::xam::online::net
