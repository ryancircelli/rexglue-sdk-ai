// SPDX-License-Identifier: BSD-3-Clause
#include "xam/system_link_tunnel.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>

#include <rex/platform.h>
#include "xam/categories.h"
#include "xam/live_broker.h"
#include "xam/system_link.h"

#if REX_PLATFORM_WIN32
#include <WinSock2.h>

#include <WS2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace rex::xam::system_link {

namespace {

constexpr auto kHelloInterval = std::chrono::seconds(5);
constexpr size_t kMaxInjectSockets = 256;
constexpr uint32_t kNodeAddressBase = 0x7F020000;  // 127.2.0.0

void Put16(uint8_t* p, uint16_t v) {
  p[0] = uint8_t(v >> 8);
  p[1] = uint8_t(v);
}
uint16_t Get16(const uint8_t* p) {
  return uint16_t(p[0] << 8 | p[1]);
}

sockaddr_in ToSockaddr(uint32_t address, uint16_t port) {
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  a.sin_addr.s_addr = htonl(address);
  return a;
}

std::string Text(HostEndpoint e) {
  return std::to_string(e.address >> 24) + "." + std::to_string((e.address >> 16) & 0xFF) + "." +
         std::to_string((e.address >> 8) & 0xFF) + "." + std::to_string(e.address & 0xFF) + ":" +
         std::to_string(e.port);
}

// Warnings a peer or relay can trigger at packet rate: the first 20 only.
bool MayWarn() {
  static std::atomic<int> left{20};
  return left.fetch_sub(1, std::memory_order_relaxed) > 0;
}

// The node id inside a node XNADDR's first 16 bytes: 7F 02 hi lo, 6 zero bytes, CC CC 4D 33 hi lo.
std::optional<uint16_t> NodeOfXnAddr(const uint8_t* p) {
  static constexpr uint8_t kZero[6]{};
  if (p[0] != 0x7F || p[1] != 0x02 || std::memcmp(p + 4, kZero, 6) != 0 || p[10] != 0xCC ||
      p[11] != 0xCC || p[12] != 'M' || p[13] != '3' || p[14] != p[2] || p[15] != p[3]) {
    return std::nullopt;
  }
  return Get16(p + 2);
}

void FillNodeXnAddr(uint16_t node, uint8_t out[kXnAddrBytes]) {
  std::memset(out, 0, kXnAddrBytes);
  out[0] = 0x7F;
  out[1] = 0x02;
  Put16(out + 2, node);
  out[10] = 0xCC;
  out[11] = 0xCC;
  out[12] = 'M';
  out[13] = '3';
  Put16(out + 14, node);
}

uint16_t RandomNodeId() {
  std::random_device random;
  for (;;) {
    const auto id = uint16_t(random());
    // Low byte 0 or 255 would read as a network or broadcast address.
    if ((id & 0xFF) != 0 && (id & 0xFF) != 0xFF) {
      return id;
    }
  }
}

}  // namespace

std::chrono::milliseconds ReconnectDelay(uint32_t attempt, uint32_t random) {
  const auto doubled = kReconnectBase * (int64_t(1) << std::min<uint32_t>(attempt, 16));
  const auto capped = std::min<std::chrono::milliseconds>(doubled, kReconnectCap);
  return capped * (80 + int64_t(random % 41)) / 100;
}

size_t WriteFrame(const FrameHeader& header, const uint8_t* payload, size_t length, uint8_t* out,
                  size_t capacity) {
  if (capacity < kFrameHeaderSize + length) {
    return 0;
  }
  std::memcpy(out, kFrameMagic.data(), 4);
  out[4] = kFrameVersion;
  out[5] = header.peer_slot;
  Put16(out + 6, header.src_port);
  Put16(out + 8, header.dst_port);
  out[10] = header.flags;
  out[11] = 0;
  Put16(out + 12, uint16_t(header.room_hash >> 16));
  Put16(out + 14, uint16_t(header.room_hash));
  if (length) {
    std::memcpy(out + kFrameHeaderSize, payload, length);
  }
  return kFrameHeaderSize + length;
}

std::optional<FrameHeader> ReadFrame(const uint8_t* data, size_t length) {
  if (length < kFrameHeaderSize || std::memcmp(data, kFrameMagic.data(), 4) != 0 ||
      data[4] != kFrameVersion) {
    return std::nullopt;
  }
  FrameHeader h;
  h.peer_slot = data[5];
  h.src_port = Get16(data + 6);
  h.dst_port = Get16(data + 8);
  h.flags = data[10];
  h.room_hash = uint32_t(Get16(data + 12)) << 16 | Get16(data + 14);
  return h;
}

uint32_t RoomHash(std::string_view room) {
  uint32_t hash = 0x811C9DC5u;
  for (char c : room) {
    const auto byte = uint8_t(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c);
    hash = (hash ^ byte) * 0x01000193u;
  }
  return hash;
}

std::optional<HostEndpoint> ParseEndpoint(std::string_view text, uint16_t default_port) {
  while (!text.empty() && text.front() == ' ')
    text.remove_prefix(1);
  while (!text.empty() && text.back() == ' ')
    text.remove_suffix(1);
  std::string host(text);
  uint16_t port = default_port;
  if (const auto colon = host.rfind(':'); colon != std::string::npos) {
    const std::string digits = host.substr(colon + 1);
    char* end = nullptr;
    const long n = std::strtol(digits.c_str(), &end, 10);
    if (digits.empty() || *end || n < 1 || n > 65535) {
      return std::nullopt;
    }
    port = uint16_t(n);
    host.resize(colon);
  }
  if (host.empty() || !port) {
    return std::nullopt;
  }
  in_addr parsed{};
  if (inet_pton(AF_INET, host.c_str(), &parsed) == 1) {
    return HostEndpoint{ntohl(parsed.s_addr), port};
  }
  const addrinfo want{.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM};
  addrinfo* found{};
  if (getaddrinfo(host.c_str(), nullptr, &want, &found) != 0 || !found) {
    return std::nullopt;
  }
  const uint32_t address =
      ntohl(reinterpret_cast<const sockaddr_in*>(found->ai_addr)->sin_addr.s_addr);
  freeaddrinfo(found);
  return HostEndpoint{address, port};
}

std::optional<Tunnel::Options> Tunnel::FromEnvironment() {
  const char* peers = std::getenv("REX_SYSTEM_LINK_PEERS");
  const char* relay = std::getenv("REX_SYSTEM_LINK_RELAY");
  Options options;
  if (relay && *relay) {
    options.relay = ParseEndpoint(relay, 0);
    if (!options.relay) {
      REXXAM_WARN("[system-link] REX_SYSTEM_LINK_RELAY={} is not host:port; relay off", relay);
    }
    const char* room = std::getenv("REX_SYSTEM_LINK_ROOM");
    options.room_hash = RoomHash(room ? room : "");
  }
  if (!options.relay && peers && *peers) {
    std::string_view rest(peers);
    while (!rest.empty()) {
      const auto comma = rest.find(',');
      const std::string_view item = rest.substr(0, comma);
      rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);
      if (item.find_first_not_of(' ') == std::string_view::npos) {
        continue;
      }
      if (auto peer = ParseEndpoint(item, kSystemLinkPort)) {
        options.peers.push_back(*peer);
      } else {
        REXXAM_WARN("[system-link] peer '{}' is not host[:port]; skipped", std::string(item));
      }
    }
  }
  if (!options.relay && options.peers.empty()) {
    return std::nullopt;
  }
  options.host_port = [](uint16_t guest_port) {
    const auto instance = LocalInstance();
    return instance ? HostPort(*instance, guest_port) : SoloHostPort(guest_port);
  };
  return options;
}

Tunnel::Tunnel(Options options)
    : node_id_(options.node_id ? options.node_id : RandomNodeId()),
      relay_(options.relay),
      room_hash_(options.room_hash),
      host_port_(options.host_port
                     ? std::move(options.host_port)
                     : std::function<uint16_t(uint16_t)>([](uint16_t port) { return port; })) {
  if (!relay_) {
    uint32_t slot = 1;
    for (const HostEndpoint& peer : options.peers) {
      bool seen = false;
      for (uint32_t s = 1; s < slot; ++s)
        seen = seen || peers_[s].real == peer;
      if (seen)
        continue;
      if (slot > 254) {
        REXXAM_WARN("[system-link] more than 254 peers; {} and later skipped", Text(peer));
        break;
      }
      peers_[slot].used = true;
      peers_[slot].real = peer;
      ++slot;
    }
    REXXAM_INFO("[system-link] peer tunnel enabled: {} direct peer(s), node {:04x}", slot - 1,
                node_id_);
    return;
  }
  relay_event_ = rex::platform::Event::CreateManualResetEvent(false);
  wake_ = rex::platform::Event::CreateManualResetEvent(false);
  if (!relay_event_ || !wake_ || !OpenRelaySocket()) {
    REXXAM_ERROR("[system-link] relay socket failed; System Link stays local");
    return;
  }
  REXXAM_INFO("[system-link] peer tunnel enabled: relay {}, room {:08x}, node {:04x}",
              Text(*relay_), room_hash_, node_id_);
  relay_thread_ = std::jthread([this](const std::stop_token& stop) { RelayLoop(stop); });
}

Tunnel::~Tunnel() {
  if (relay_thread_.joinable()) {
    relay_thread_.request_stop();
    wake_->Set();
    relay_thread_.join();
  }
}

uint32_t Tunnel::NodeAddress() const {
  return kNodeAddressBase | node_id_;
}

std::optional<uint8_t> Tunnel::SlotOf(uint32_t address) const {
  if (auto slot = TunnelSlotOf(address)) {
    // Relay members are whoever the relay names; direct peers are the listed ones.
    if (relay_ || peers_[*slot].used)
      return uint8_t(*slot);
    return std::nullopt;
  }
  if ((address & 0xFFFF0000u) == kNodeAddressBase && uint16_t(address) != node_id_) {
    for (uint32_t s = 1; s <= 254; ++s) {
      if (peers_[s].node == uint16_t(address))
        return uint8_t(s);
    }
  }
  return std::nullopt;
}

void Tunnel::Learn(uint8_t slot, const uint8_t* data, size_t length) {
  for (size_t i = 0; i + 16 <= length; ++i) {
    if (data[i] != 0x7F)
      continue;
    if (auto node = NodeOfXnAddr(data + i); node && *node != node_id_) {
      if (peers_[slot].node != *node) {
        REXXAM_INFO("[system-link] peer 0.0.2.{} is node {:04x}", slot, *node);
        peers_[slot].node = *node;
      }
      return;
    }
  }
}

std::optional<int> Tunnel::Route(uint16_t src_port, uint32_t address, uint16_t port,
                                 const uint8_t* data, size_t length, const SendRaw& send_raw) {
  if (address == NodeAddress()) {
    return send_raw(kLoopbackAddress, host_port_(port));
  }
  HostEndpoint real;
  uint8_t slot;
  {
    std::lock_guard lock(mutex_);
    const auto found = SlotOf(address);
    if (!found)
      return std::nullopt;
    slot = *found;
    real = peers_[slot].real;
  }
  if (relay_) {
    return SendFrame({slot, src_port, port, 0, room_hash_}, data, length);
  }
  return send_raw(real.address, port == kSystemLinkPort ? real.port : port);
}

bool Tunnel::FanOut(uint16_t src_port, uint16_t port, const uint8_t* data, size_t length,
                    const SendRaw& send_raw) {
  if (relay_) {
    return SendFrame({0, src_port, port, kFrameBroadcast, room_hash_}, data, length) >= 0;
  }
  std::vector<HostEndpoint> targets;
  {
    std::lock_guard lock(mutex_);
    for (uint32_t s = 1; s <= 254 && peers_[s].used; ++s)
      targets.push_back(peers_[s].real);
  }
  bool sent = false;
  for (const HostEndpoint& peer : targets) {
    sent = send_raw(peer.address, port == kSystemLinkPort ? peer.port : port) >= 0 || sent;
  }
  return sent;
}

bool Tunnel::ToGuestSource(uint32_t& address, uint16_t& port, const uint8_t* data, size_t length) {
  std::lock_guard lock(mutex_);
  if (relay_) {
    if (address != kLoopbackAddress)
      return false;
    const auto it = inject_ports_.find(port);
    if (it == inject_ports_.end())
      return false;
    const auto slot = uint8_t(it->second >> 16);
    address = TunnelStandIn(slot);
    port = uint16_t(it->second);
    Learn(slot, data, length);
    return true;
  }
  // The listed entry with this exact endpoint, else the first with this address.
  uint32_t match = 0;
  for (uint32_t s = 1; s <= 254 && peers_[s].used; ++s) {
    if (peers_[s].real.address != address)
      continue;
    if (peers_[s].real.port == port) {
      match = s;
      break;
    }
    if (!match)
      match = s;
  }
  if (!match)
    return false;
  if (port == peers_[match].real.port)
    port = kSystemLinkPort;
  address = TunnelStandIn(match);
  Learn(uint8_t(match), data, length);
  return true;
}

std::optional<HostEndpoint> Tunnel::ConnectEndpoint(uint32_t address, uint16_t port) const {
  std::lock_guard lock(mutex_);
  if (relay_) {
    if (SlotOf(address) && MayWarn()) {
      REXXAM_WARN("[system-link] stream connections do not go through the relay");
    }
    return std::nullopt;
  }
  const auto slot = SlotOf(address);
  if (!slot)
    return std::nullopt;
  const HostEndpoint real = peers_[*slot].real;
  return HostEndpoint{real.address, port == kSystemLinkPort ? real.port : port};
}

void Tunnel::FillXnAddr(uint8_t out[kXnAddrBytes]) const {
  FillNodeXnAddr(node_id_, out);
}

std::optional<uint32_t> Tunnel::StandInOfXnAddr(const uint8_t xnaddr[kXnAddrBytes]) const {
  const auto node = NodeOfXnAddr(xnaddr);
  if (!node || *node == node_id_)
    return std::nullopt;
  std::lock_guard lock(mutex_);
  for (uint32_t s = 1; s <= 254; ++s) {
    if (peers_[s].node == *node)
      return TunnelStandIn(s);
  }
  return std::nullopt;
}

bool Tunnel::XnAddrOfStandIn(uint32_t address, uint8_t out[kXnAddrBytes]) const {
  const auto slot = TunnelSlotOf(address);
  if (!slot)
    return false;
  std::lock_guard lock(mutex_);
  if (!peers_[*slot].node)
    return false;
  FillNodeXnAddr(peers_[*slot].node, out);
  return true;
}

bool Tunnel::OpenRelaySocket() {
  rex::platform::Socket socket = rex::platform::Socket::Create(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  const sockaddr_in any = ToSockaddr(INADDR_ANY, 0);
  if (!socket.IsValid() || socket.Bind(reinterpret_cast<const sockaddr*>(&any), sizeof(any)) != 0 ||
      socket.Prepare(relay_event_.get()) != 0) {
    return false;
  }
  std::lock_guard lock(mutex_);
  relay_socket_ = std::move(socket);
  return true;
}

int Tunnel::SendFrame(const FrameHeader& header, const uint8_t* data, size_t length) {
  if (length > kMaxPayload)
    return -1;
  std::vector<uint8_t> frame(kFrameHeaderSize + length);
  WriteFrame(header, data, length, frame.data(), frame.size());
  const sockaddr_in to = ToSockaddr(relay_->address, relay_->port);
  int sent = -1;
  {
    std::lock_guard lock(mutex_);
    if (relay_socket_.IsValid()) {
      sent = relay_socket_.SendTo(frame.data(), int(frame.size()), 0,
                                  reinterpret_cast<const sockaddr*>(&to), sizeof(to));
    }
  }
  if (sent < 0) {
    // The relay thread reopens the socket.
    if (!relay_broken_.exchange(true, std::memory_order_relaxed) || MayWarn())
      REXXAM_WARN("[system-link] send to relay {} failed", Text(*relay_));
    return -1;
  }
  return int(length);
}

void Tunnel::Deliver(const FrameHeader& header, const uint8_t* payload, size_t length) {
  const uint32_t key = uint32_t(header.peer_slot) << 16 | header.src_port;
  std::lock_guard lock(mutex_);
  auto it = inject_.find(key);
  if (it == inject_.end()) {
    if (inject_.size() >= kMaxInjectSockets) {
      if (MayWarn())
        REXXAM_WARN("[system-link] too many relay sources; datagram dropped");
      return;
    }
    rex::platform::Socket socket = rex::platform::Socket::Create(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in local = ToSockaddr(kLoopbackAddress, 0);
    int local_len = sizeof(local);
    if (!socket.IsValid() ||
        socket.Bind(reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != 0 ||
        socket.GetLocalName(reinterpret_cast<sockaddr*>(&local), &local_len) != 0) {
      if (MayWarn())
        REXXAM_WARN("[system-link] no local socket for a relayed datagram");
      return;
    }
    inject_ports_[ntohs(local.sin_port)] = key;
    it = inject_.emplace(key, std::move(socket)).first;
    peers_[header.peer_slot].used = true;
  }
  const sockaddr_in to = ToSockaddr(kLoopbackAddress, host_port_(header.dst_port));
  it->second.SendTo(payload, int(length), 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
}

void Tunnel::RelayLoop(const std::stop_token& stop) {
  std::vector<uint8_t> buffer(65536);
  auto next_hello = std::chrono::steady_clock::now();
  std::minstd_rand jitter(std::random_device{}());
  uint32_t attempt = 0;
  while (!stop.stop_requested()) {
    if (relay_broken_.load(std::memory_order_relaxed)) {
      if (attempt == kMaxRelayReconnects) {
        REXXAM_ERROR(
            "[system-link] relay {} unreachable after {} reconnects; System Link stays "
            "local until the title restarts",
            Text(*relay_), attempt);
        rex::platform::Wait(wake_.get(), false, std::chrono::milliseconds::max());
        return;
      }
      const auto delay = ReconnectDelay(attempt++, uint32_t(jitter()));
      REXXAM_INFO("[system-link] reconnecting to relay {} in {} ms (attempt {}/{})", Text(*relay_),
                  delay.count(), attempt, kMaxRelayReconnects);
      // wake_ is set only to stop.
      if (rex::platform::Wait(wake_.get(), false, delay) == rex::platform::WaitResult::kSuccess)
        return;
      if (!OpenRelaySocket())
        continue;
      relay_broken_.store(false, std::memory_order_relaxed);
      next_hello = std::chrono::steady_clock::now();  // the hello tests the new socket
    }
    if (std::chrono::steady_clock::now() >= next_hello) {
      // The hello is also the keepalive that holds the NAT mapping and the relay's member slot.
      if (SendFrame({0, 0, 0, kFrameHello, room_hash_}, nullptr, 0) >= 0 && attempt) {
        REXXAM_INFO("[system-link] relay {} reconnected", Text(*relay_));
        attempt = 0;
      }
      next_hello = std::chrono::steady_clock::now() + kHelloInterval;
    }
    sockaddr_in from{};
    int from_len = sizeof(from);
    const int got = relay_socket_.RecvFrom(buffer.data(), int(buffer.size()), 0,
                                           reinterpret_cast<sockaddr*>(&from), &from_len);
    if (got < 0) {
      if (!rex::platform::IsSocketWouldBlock())
        relay_broken_.store(true, std::memory_order_relaxed);
      if (relay_broken_.load(std::memory_order_relaxed))
        continue;  // straight to the backoff
      const std::array waits{
          rex::platform::SocketWait{relay_socket_.GetHandle(), relay_event_.get(),
                                    rex::platform::SocketReady::kRead},
          rex::platform::SocketWait{relay_socket_.GetHandle(), wake_.get(),
                                    rex::platform::SocketReady::kNone}};
      rex::platform::WaitSockets(waits, false, std::chrono::milliseconds(1000));
      continue;
    }
    // Only the relay speaks for the room.
    if (ntohl(from.sin_addr.s_addr) != relay_->address || ntohs(from.sin_port) != relay_->port) {
      continue;
    }
    const auto header = ReadFrame(buffer.data(), size_t(got));
    if (!header || header->room_hash != room_hash_ || (header->flags & kFrameHello) ||
        header->peer_slot < 1 || header->peer_slot > 254) {
      if (!header && MayWarn())
        REXXAM_WARN("[system-link] relay sent a datagram that is not a frame");
      continue;
    }
    Deliver(*header, buffer.data() + kFrameHeaderSize, size_t(got) - kFrameHeaderSize);
  }
}

namespace {
std::mutex active_mutex;
std::shared_ptr<Tunnel> active;
// 0 = read the environment on next use, 1 = off, 2 = on.
std::atomic<int> active_state{0};
}  // namespace

std::shared_ptr<Tunnel> ActiveTunnel() {
  if (active_state.load(std::memory_order_acquire) == 1) {
    return nullptr;
  }
  std::lock_guard lock(active_mutex);
  if (active_state.load(std::memory_order_relaxed) == 0) {
    if (auto options = Tunnel::FromEnvironment()) {
      active = std::make_shared<Tunnel>(std::move(*options));
    }
    active_state.store(active ? 2 : 1, std::memory_order_release);
  }
  return active;
}

void ShutdownTunnel() {
  live::ShutdownBroker();
  std::shared_ptr<Tunnel> closing;
  {
    std::lock_guard lock(active_mutex);
    closing = std::move(active);
    active_state.store(0, std::memory_order_release);
  }
  if (closing) {
    REXXAM_INFO("[system-link] peer tunnel closed");
  }
}

}  // namespace rex::xam::system_link
