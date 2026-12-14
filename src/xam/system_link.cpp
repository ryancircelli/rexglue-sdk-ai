// SPDX-License-Identifier: 0BSD
#include <algorithm>
#include <atomic>
#include <cstdlib>

#include <rex/instance_env.h>
#include "xam/categories.h"
#include "xam/system_link.h"

namespace rex::xam::system_link {

namespace {

// A privileged guest port P uses slot P % 16 of a copy's block. Which P that was cannot be read
// back from the host port, so each slot remembers the last guest port this process mapped to it
// (the copies run the same title, so they use the same ports).
std::atomic<uint16_t> privileged_slot_ports[kPortsPerInstance];

bool IsPrivilegedPort(uint16_t port) {
  return port > 0 && port < 1024;
}

}  // namespace

std::optional<uint32_t> ParseInstance(const char* value) {
  if (!value || !*value) {
    return std::nullopt;
  }
  uint32_t instance = 0;
  for (const char* c = value; *c; ++c) {
    if (*c < '0' || *c > '9') {
      return std::nullopt;
    }
    instance = instance * 10 + uint32_t(*c - '0');
    if (instance >= kMaxInstances) {
      return std::nullopt;
    }
  }
  return instance;
}

std::optional<uint32_t> LocalInstance() {
  static const std::optional<uint32_t> instance = [] {
    auto parsed = ParseInstance(InstanceEnv());
    if (parsed) {
      REXXAM_INFO("System Link: copy {} of this title, title address 127.0.1.{}", *parsed,
                  *parsed + 1);
    }
    return parsed;
  }();
  return instance;
}

std::optional<uint32_t> InstanceOfAddress(uint32_t address) {
  if (address >= kFirstInstanceAddress && address < kFirstInstanceAddress + kMaxInstances) {
    return address - kFirstInstanceAddress;
  }
  return std::nullopt;
}

uint32_t StandInAddress(uint32_t address) {
  return InstanceOfAddress(address) ? address & 0x00FFFFFFu : address;
}

uint32_t PeerAddress(uint32_t address) {
  const uint32_t title = address | (kLoopbackAddress & 0xFF000000u);
  return !(address >> 24) && InstanceOfAddress(title) ? title : address;
}

bool IsMappedPort(uint16_t guest_port) {
  return IsPrivilegedPort(guest_port) ||
         std::ranges::find(kLinkPorts, guest_port) != kLinkPorts.end();
}

namespace {
// REX_NET_SYSTEM_PORT_OFFSET moves the copies' port blocks too, so two copy groups (two test jobs) never share ports.
uint32_t CopyBlocksOffset() {
  static const uint32_t offset = [] {
    const char* v = std::getenv("REX_NET_SYSTEM_PORT_OFFSET");
    const long n = (v && *v) ? std::strtol(v, nullptr, 10) : 0;
    return (n >= 1024 && n <= 65535 - 2 * kPortsPerInstance * kMaxInstances) ? uint32_t(n) : 0u;
  }();
  return offset;
}
uint32_t SystemLinkBase(uint32_t offset) {
  return offset ? offset : kSystemLinkPort;
}
uint32_t PrivilegedBase(uint32_t offset) {
  return offset ? offset + kPortsPerInstance * kMaxInstances : kPrivilegedPortBase;
}
}  // namespace

uint16_t HostPort(uint32_t instance, uint16_t guest_port) {
  return HostPortAt(CopyBlocksOffset(), instance, guest_port);
}

uint16_t AnyPortHostPort(uint32_t instance, uint16_t guest_port) {
  return AnyPortHostPortAt(CopyBlocksOffset(), instance, guest_port);
}

uint16_t AnyPortHostPortAt(uint32_t offset, uint32_t instance, uint16_t guest_port) {
  return uint16_t(PrivilegedBase(offset) + kPortsPerInstance * instance + guest_port % kPortsPerInstance);
}

std::optional<GuestEndpoint> GuestEndpointOfHostPort(uint16_t host_port) {
  return GuestEndpointAt(CopyBlocksOffset(), host_port);
}

uint16_t HostPortAt(uint32_t offset, uint32_t instance, uint16_t guest_port) {
  const auto link_port = std::ranges::find(kLinkPorts, guest_port);
  if (link_port != kLinkPorts.end()) {
    return uint16_t(SystemLinkBase(offset) + kPortsPerInstance * instance +
                    (link_port - kLinkPorts.begin()));
  }
  if (IsPrivilegedPort(guest_port)) {
    const uint16_t slot = guest_port % kPortsPerInstance;
    privileged_slot_ports[slot].store(guest_port, std::memory_order_relaxed);
    return uint16_t(PrivilegedBase(offset) + kPortsPerInstance * instance + slot);
  }
  return guest_port;
}

namespace {
std::atomic<uint16_t> bind_clash_port{0};
}  // namespace

void NoteBindClash(uint16_t host_port) {
  bind_clash_port.store(host_port, std::memory_order_relaxed);
}

uint16_t LastBindClash() {
  return bind_clash_port.load(std::memory_order_relaxed);
}

uint16_t SoloHostPort(uint16_t guest_port) {
  static const uint32_t offset = [] {
    const char* v = std::getenv("REX_NET_SYSTEM_PORT_OFFSET");
    const long n = (v && *v) ? std::strtol(v, nullptr, 10) : 0;
    return (n >= 1024 && n <= 65535 - kPortsPerInstance) ? uint32_t(n) : 0u;
  }();
  if (!offset || (guest_port != kSystemLinkPort && !IsPrivilegedPort(guest_port))) {
    return guest_port;
  }
  // shortcut: the title's own broadcasts to 3074 do not reach its moved socket; only test runs set this.
  return uint16_t(offset + (guest_port == kSystemLinkPort ? kPortsPerInstance : guest_port % kPortsPerInstance));
}

std::optional<GuestEndpoint> GuestEndpointAt(uint32_t offset, uint16_t host_port) {
  const uint32_t link_base = SystemLinkBase(offset), privileged_base = PrivilegedBase(offset);
  if (host_port >= link_base && host_port < link_base + kPortsPerInstance * kMaxInstances) {
    const uint32_t index = host_port - link_base;
    const uint32_t slot = index % kPortsPerInstance;
    if (slot < kLinkPorts.size()) {
      return GuestEndpoint{index / kPortsPerInstance, kLinkPorts[slot]};
    }
  }
  if (host_port >= privileged_base &&
      host_port < privileged_base + kPortsPerInstance * kMaxInstances) {
    const uint32_t index = host_port - privileged_base;
    const uint16_t guest_port =
        privileged_slot_ports[index % kPortsPerInstance].load(std::memory_order_relaxed);
    // A slot this process never used: the host port itself still reaches that socket.
    return GuestEndpoint{index / kPortsPerInstance, guest_port ? guest_port : host_port};
  }
  return std::nullopt;
}

bool IsBroadcastAddress(uint32_t address) {
  return address == 0xFFFFFFFF || (address & 0xFF) == 0xFF;
}

}  // namespace rex::xam::system_link
