// SPDX-License-Identifier: 0BSD
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>

#include <rex/instance_env.h>
#include "xam/categories.h"
#include "xam/system_link.h"
#include <rex/xam/online_link.h>

#if REX_PLATFORM_WIN32
#include <WinSock2.h>
#include <WS2tcpip.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace rex::xam::system_link {

namespace {

// A privileged guest port P uses slot P % 16 of a copy's block. Which P that was cannot be read
// back from the host port, so each slot remembers the last guest port this process mapped to it
// (the copies run the same title, so they use the same ports).
std::atomic<uint16_t> privileged_slot_ports[kPortsPerInstance];

// Host-port offset for System Link guest ports below 1024 (REX_NET_SYSTEM_PORT_OFFSET).
int32_t PortOffset() {
  const char* v = std::getenv("REX_NET_SYSTEM_PORT_OFFSET");
  const int32_t value = (v && *v) ? std::atoi(v) : 30000;
  return std::max(0, std::min(64511, value));
}

struct LanCache {
  std::mutex mutex;
  std::chrono::steady_clock::time_point sampled{};
  bool valid = false;
  uint32_t ip = 0;
  uint32_t mask = 0;
};

LanCache lan_cache;

bool SampleLanAddress(uint32_t* ip, uint32_t* mask) {
#if REX_PLATFORM_WIN32
  return false;
#else
  ifaddrs* interfaces = nullptr;
  if (getifaddrs(&interfaces) != 0) {
    return false;
  }
  bool found = false;
  for (ifaddrs* it = interfaces; it && !found; it = it->ifa_next) {
    if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET || !it->ifa_netmask ||
        !it->ifa_broadaddr || !(it->ifa_flags & IFF_UP) || (it->ifa_flags & IFF_LOOPBACK) ||
        !(it->ifa_flags & IFF_BROADCAST)) {
      continue;
    }
    const auto* address = reinterpret_cast<const sockaddr_in*>(it->ifa_addr);
    const auto* netmask = reinterpret_cast<const sockaddr_in*>(it->ifa_netmask);
    *ip = ntohl(address->sin_addr.s_addr);
    *mask = ntohl(netmask->sin_addr.s_addr);
    found = true;
  }
  freeifaddrs(interfaces);
  return found;
#endif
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

bool IsMappedPort(uint16_t guest_port) {
  return guest_port == kSystemLinkPort || (guest_port > 0 && guest_port < 1024);
}

uint16_t HostPort(uint32_t instance, uint16_t guest_port) {
  if (guest_port == kSystemLinkPort) {
    return uint16_t(kSystemLinkPort + kPortsPerInstance * instance);
  }
  if (IsMappedPort(guest_port)) {
    const uint16_t slot = guest_port % kPortsPerInstance;
    privileged_slot_ports[slot].store(guest_port, std::memory_order_relaxed);
    return uint16_t(kPrivilegedPortBase + kPortsPerInstance * instance + slot);
  }
  return guest_port;
}

uint16_t HostPort(uint16_t guest_port) {
  if (auto instance = LocalInstance()) {
    return HostPort(*instance, guest_port);
  }
  if (guest_port > 0 && guest_port < 1024) {
    const int32_t offset = PortOffset();
    return uint16_t(guest_port + offset);
  }
  return guest_port;
}

uint16_t GuestPort(uint16_t host_port) {
  if (LocalInstance()) {
    if (auto endpoint = GuestEndpointOfHostPort(host_port)) {
      return endpoint->port;
    }
    return host_port;
  }
  const int32_t offset = PortOffset();
  if (host_port > offset && host_port <= offset + 1023) {
    return uint16_t(host_port - offset);
  }
  return host_port;
}

std::optional<GuestEndpoint> GuestEndpointOfHostPort(uint16_t host_port) {
  if (host_port >= kSystemLinkPort &&
      host_port < kSystemLinkPort + kPortsPerInstance * kMaxInstances &&
      (host_port - kSystemLinkPort) % kPortsPerInstance == 0) {
    return GuestEndpoint{uint32_t(host_port - kSystemLinkPort) / kPortsPerInstance,
                         kSystemLinkPort};
  }
  if (host_port >= kPrivilegedPortBase &&
      host_port < kPrivilegedPortBase + kPortsPerInstance * kMaxInstances) {
    const uint32_t offset = host_port - kPrivilegedPortBase;
    const uint16_t guest_port =
        privileged_slot_ports[offset % kPortsPerInstance].load(std::memory_order_relaxed);
    return GuestEndpoint{offset / kPortsPerInstance, guest_port ? guest_port : host_port};
  }
  return std::nullopt;
}

bool IsBroadcastAddress(uint32_t address) {
  return address == 0xFFFFFFFF || (address & 0xFF) == 0xFF;
}

bool LanAddress(uint32_t* ip, uint32_t* mask) {
  std::lock_guard lock(lan_cache.mutex);
  const auto now = std::chrono::steady_clock::now();
  if (now - lan_cache.sampled >= std::chrono::seconds(5)) {
    lan_cache.valid = SampleLanAddress(&lan_cache.ip, &lan_cache.mask);
    lan_cache.sampled = now;
  }
  if (ip) {
    *ip = lan_cache.ip;
  }
  if (mask) {
    *mask = lan_cache.mask;
  }
  return lan_cache.valid;
}

bool TitleAddress(uint32_t* ip) {
  if (!ip) {
    return false;
  }
  if (auto instance = LocalInstance()) {
    *ip = InstanceAddress(*instance);
    return true;
  }
  const uint32_t public_ip = online::PublicAddress();
  if (public_ip) {
    *ip = public_ip;
    return true;
  }
  if (LanAddress(ip, nullptr)) {
    return true;
  }
  *ip = kLoopbackAddress;
  return true;
}

bool IsSelf(uint32_t ip) {
  uint32_t own = 0;
  TitleAddress(&own);
  if (ip == own || ip == kLoopbackAddress) {
    return true;
  }
  uint32_t lan = 0;
  return LanAddress(&lan, nullptr) && ip == lan;
}

bool OnLan(uint32_t ip) {
  uint32_t lan = 0;
  uint32_t mask = 0;
  return LanAddress(&lan, &mask) && (ip & mask) == (lan & mask);
}

}  // namespace rex::xam::system_link
