// SPDX-License-Identifier: 0BSD
// System Link between several copies of one game on one host. With REX_INSTANCE = N (0 to 15) copy
// N reports title address 127.0.1.(N+1) and its System Link ports are moved to host ports of its
// own, so the copies can all bind them on the host's 127.0.0.1 and still find each other. Without
// REX_INSTANCE none of this applies.
#pragma once

#include <array>
#include <cstdint>
#include <optional>

#include <rex/platform.h>

namespace rex::xam::system_link {

constexpr uint32_t kMaxInstances = 16;
constexpr uint32_t kLoopbackAddress = 0x7F000001;       // 127.0.0.1
constexpr uint32_t kFirstInstanceAddress = 0x7F000101;  // 127.0.1.1, the address of copy 0
constexpr uint16_t kSystemLinkPort = 3074;
constexpr uint16_t kUE3DiscoveryPort = 14001;
constexpr uint16_t kUE3GamePort = 7777;
// Fixed guest ports mapped into slots 0..N-1 of each copy's System Link block.
constexpr std::array<uint16_t, 3> kLinkPorts{kSystemLinkPort, kUE3DiscoveryPort, kUE3GamePort};
constexpr uint16_t kPortsPerInstance = 16;
// Guest ports below 1024 live in a 16-port block per copy starting here (host ports 33074-33329).
constexpr uint16_t kPrivilegedPortBase = 33074;

// The copy number in an REX_INSTANCE value: 0 to 15, else none.
REX_XAM_API std::optional<uint32_t> ParseInstance(const char* value);
// This process's copy number, read from the environment once.
REX_XAM_API std::optional<uint32_t> LocalInstance();

// Title address of copy `instance` (host byte order).
constexpr uint32_t InstanceAddress(uint32_t instance) {
  return kFirstInstanceAddress + instance;
}
// The copy whose title address is `address` (host byte order), if it is one.
REX_XAM_API std::optional<uint32_t> InstanceOfAddress(uint32_t address);

// Real XNet hands a title a stand-in IN_ADDR for a peer (first byte 0) and maps it back when the title sends to it;
// Halo 3 connects its game channel only to such an address. A copy's title address 127.0.1.x stands in as 0.0.1.x.
// Other addresses stay as they are.
REX_XAM_API uint32_t StandInAddress(uint32_t address);
// The title address behind a stand-in (0.0.1.x -> 127.0.1.x); other addresses stay as they are.
REX_XAM_API uint32_t PeerAddress(uint32_t address);

// A peer on another device (system_link_tunnel.h) stands in as 0.0.2.<slot>, slot 1 to 254.
constexpr uint32_t kTunnelStandInBase = 0x00000200;
constexpr uint32_t TunnelStandIn(uint32_t slot) {
  return kTunnelStandInBase | slot;
}
constexpr std::optional<uint32_t> TunnelSlotOf(uint32_t address) {
  const uint32_t slot = address & 0xFF;
  if ((address & 0xFFFFFF00u) == kTunnelStandInBase && slot >= 1 && slot <= 254) {
    return slot;
  }
  return std::nullopt;
}

// Guest ports a copy's datagram socket on "any port" (port 0) takes in its own block, highest first, so the other
// copies see it come from this copy's address rather than 127.0.0.1 (their own). The low slots stay free for the
// ports titles bind themselves.
constexpr uint16_t kFirstAnyPort = 1023;
constexpr uint16_t kLastAnyPort = 1018;

// True for fixed guest ports mapped per copy: 1 to 1023 and Xbox/UE3 System Link ports.
REX_XAM_API bool IsMappedPort(uint16_t guest_port);
// Host port that copy `instance` uses for `guest_port`. Ports that are not mapped stay the same.
REX_XAM_API uint16_t HostPort(uint32_t instance, uint16_t guest_port);
// Candidate host port for a port-0 datagram socket's assigned guest port. Does not publish the slot mapping.
REX_XAM_API uint16_t AnyPortHostPort(uint32_t instance, uint16_t guest_port);
REX_XAM_API uint16_t AnyPortHostPortAt(uint32_t offset, uint32_t instance, uint16_t guest_port);

// Host port for `guest_port` in a process that is not a numbered copy. With REX_NET_SYSTEM_PORT_OFFSET
// set (1024..65519) the mapped ports move into a 17-port block there (3074 -> offset + 16, a port
// below 1024 -> offset + port % 16), so games started side by side (test runs) do not fight over
// 3074; unset, every port stays the same.
REX_XAM_API uint16_t SoloHostPort(uint16_t guest_port);

// A bind that failed because another program holds the host port. The title's next self-restart is
// stopped with an ERROR naming the port instead of looping (a second copy started by hand).
REX_XAM_API void NoteBindClash(uint16_t host_port);
REX_XAM_API uint16_t LastBindClash();

struct GuestEndpoint {
  uint32_t instance;
  uint16_t port;
};
// The copy and guest port behind a mapped host port, if it is one.
REX_XAM_API std::optional<GuestEndpoint> GuestEndpointOfHostPort(uint16_t host_port);
// The same mappings for a given REX_NET_SYSTEM_PORT_OFFSET (0 = none): copies' blocks start at the offset.
REX_XAM_API uint16_t HostPortAt(uint32_t offset, uint32_t instance, uint16_t guest_port);
REX_XAM_API std::optional<GuestEndpoint> GuestEndpointAt(uint32_t offset, uint16_t host_port);

// 255.255.255.255 or a subnet broadcast address (host byte order).
REX_XAM_API bool IsBroadcastAddress(uint32_t address);

}  // namespace rex::xam::system_link
