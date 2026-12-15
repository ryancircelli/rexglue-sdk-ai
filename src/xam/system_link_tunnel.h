// SPDX-License-Identifier: BSD-3-Clause
// System Link between devices. Off unless REX_SYSTEM_LINK_PEERS or REX_SYSTEM_LINK_RELAY is set.
//
// Mode A, REX_SYSTEM_LINK_PEERS=host[:port],...: a System Link broadcast also goes, as a plain
// datagram, to every listed peer (port = where that peer's guest port 3074 lives, default 3074;
// other guest ports go to the same port number). Peer N (1-based, in list order) shows up to the
// title as 0.0.2.N.
//
// Mode B, REX_SYSTEM_LINK_RELAY=host:port with REX_SYSTEM_LINK_ROOM=<code>: every datagram for a
// tunnel peer, and every System Link broadcast, goes to the relay wrapped in an "M360" frame
// (layout below). The relay numbers the room's members 1..254; member N shows up as 0.0.2.N.
//
// In both modes the title's XNADDR carries a node id (127.2.hi.lo, MAC CC:CC:4D:33:hi:lo), and a
// peer's id is learned from the datagrams it sends, so XNetXnAddrToInAddr finds the peer's
// stand-in.
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <vector>

#include <rex/platform/socket.h>
#include <rex/platform/sync.h>

namespace rex::xam::system_link {

// "M360" frame: magic(4) version(1) peer_slot(1) guest_src_port(2) guest_dst_port(2) flags(1)
// reserved(1) room_hash(4), then the payload. Multi-byte fields are big-endian.
// Engine to relay: peer_slot = destination member (0 with kFrameBroadcast). Relay to engine:
// peer_slot = the sending member.
constexpr std::array<uint8_t, 4> kFrameMagic{'M', '3', '6', '0'};
constexpr uint8_t kFrameVersion = 1;
constexpr size_t kFrameHeaderSize = 16;
constexpr uint8_t kFrameBroadcast = 0x01;
// Empty frame the engine sends at start and every few seconds so the relay knows it (and NATs keep
// the mapping). The relay does not forward it.
constexpr uint8_t kFrameHello = 0x02;
constexpr size_t kMaxPayload = 65507 - kFrameHeaderSize;

struct FrameHeader {
  uint8_t peer_slot = 0;
  uint16_t src_port = 0;
  uint16_t dst_port = 0;
  uint8_t flags = 0;
  uint32_t room_hash = 0;
};

// Writes header + payload into out; returns the frame size, 0 if out is too small.
size_t WriteFrame(const FrameHeader& header, const uint8_t* payload, size_t length, uint8_t* out,
                  size_t capacity);
// The header of a well-formed frame (magic, version, size); the payload follows it.
std::optional<FrameHeader> ReadFrame(const uint8_t* data, size_t length);
// FNV-1a 32 of the room code with ASCII a-z upper-cased.
uint32_t RoomHash(std::string_view room);

// IPv4 address and port, host byte order.
struct HostEndpoint {
  uint32_t address = 0;
  uint16_t port = 0;
  bool operator==(const HostEndpoint&) const = default;
};
// "host[:port]"; host is dotted IPv4 or a name resolved now. No port gives default_port.
std::optional<HostEndpoint> ParseEndpoint(std::string_view text, uint16_t default_port);

constexpr size_t kXnAddrBytes = 36;

// Relay socket reconnects after a failed send (network change, a socket the OS closed while the
// app slept): 250 ms doubling to 8 s, each +-20% jitter, at most kMaxRelayReconnects in a row.
constexpr std::chrono::milliseconds kReconnectBase{250};
constexpr std::chrono::milliseconds kReconnectCap{8000};
constexpr uint32_t kMaxRelayReconnects = 10;
// Wait before reconnect `attempt` (0-based); `random` picks the jitter.
std::chrono::milliseconds ReconnectDelay(uint32_t attempt, uint32_t random);

class Tunnel {
 public:
  struct Options {
    std::vector<HostEndpoint> peers;    // Mode A
    std::optional<HostEndpoint> relay;  // Mode B (peers are then ignored)
    uint32_t room_hash = 0;
    uint16_t node_id = 0;  // 0 = random
    // Host port of this node's socket for a guest port: where relayed datagrams are delivered.
    std::function<uint16_t(uint16_t)> host_port;
  };
  // Sends the title's datagram as is to a real address (through the title's socket).
  using SendRaw = std::function<int(uint32_t address, uint16_t port)>;

  // Options from REX_SYSTEM_LINK_PEERS / _RELAY / _ROOM, none when neither is set or usable.
  static std::optional<Options> FromEnvironment();

  explicit Tunnel(Options options);
  ~Tunnel();
  Tunnel(const Tunnel&) = delete;
  Tunnel& operator=(const Tunnel&) = delete;

  bool relayed() const { return relay_.has_value(); }
  // Mode B: false from a failed relay send until a new socket sends again.
  bool relay_up() const { return relay_ && !relay_broken_.load(std::memory_order_relaxed); }
  uint16_t node_id() const { return node_id_; }
  // 127.2.hi.lo: this node's title address.
  uint32_t NodeAddress() const;

  // A datagram to a tunnel peer (its stand-in or node address): sent and the result returned.
  // Other destinations: none, the caller sends it.
  std::optional<int> Route(uint16_t src_port, uint32_t address, uint16_t port, const uint8_t* data,
                           size_t length, const SendRaw& send_raw);
  // A System Link broadcast: a copy to every peer (or the relay). True if any copy went out.
  bool FanOut(uint16_t src_port, uint16_t port, const uint8_t* data, size_t length,
              const SendRaw& send_raw);
  // A received datagram's real source becomes the peer's stand-in and guest port. False when it
  // is not from a tunnel peer. Learns the peer's node id from the payload.
  bool ToGuestSource(uint32_t& address, uint16_t& port, const uint8_t* data, size_t length);
  // Real endpoint for a stream connect to a Mode A peer's stand-in.
  std::optional<HostEndpoint> ConnectEndpoint(uint32_t address, uint16_t port) const;

  // This node's XNADDR (guest byte layout).
  void FillXnAddr(uint8_t out[kXnAddrBytes]) const;
  // Stand-in of the peer whose XNADDR this is, once its node id was seen.
  std::optional<uint32_t> StandInOfXnAddr(const uint8_t xnaddr[kXnAddrBytes]) const;
  // The XNADDR of the peer behind a stand-in, once its node id was seen.
  bool XnAddrOfStandIn(uint32_t address, uint8_t out[kXnAddrBytes]) const;

 private:
  struct Peer {
    bool used = false;
    HostEndpoint real;  // Mode A only
    uint16_t node = 0;  // learned node id, 0 = not yet
  };
  std::optional<uint8_t> SlotOf(uint32_t address) const;         // needs mutex_
  void Learn(uint8_t slot, const uint8_t* data, size_t length);  // needs mutex_
  bool OpenRelaySocket();
  int SendFrame(const FrameHeader& header, const uint8_t* data, size_t length);
  void Deliver(const FrameHeader& header, const uint8_t* payload, size_t length);
  void RelayLoop(const std::stop_token& stop);

  const uint16_t node_id_;
  const std::optional<HostEndpoint> relay_;
  const uint32_t room_hash_;
  const std::function<uint16_t(uint16_t)> host_port_;

  mutable std::mutex mutex_;
  std::array<Peer, 256> peers_{};  // index = slot, 1..254
  // Mode B: a loopback socket per (member, guest source port) delivers relayed datagrams.
  std::map<uint32_t, rex::platform::Socket> inject_;  // key slot << 16 | src port
  std::map<uint16_t, uint32_t> inject_ports_;         // its local port -> key

  rex::platform::Socket relay_socket_;  // replaced by the relay thread, under mutex_
  std::atomic<bool> relay_broken_{false};
  std::unique_ptr<rex::platform::Event> relay_event_, wake_;
  std::jthread relay_thread_;
};

// The process's tunnel, made from the environment on first use; null when System Link stays local.
std::shared_ptr<Tunnel> ActiveTunnel();
// Closes it (title exit, so an in-app game switch starts clean); the next ActiveTunnel reads the
// environment again. Also ends this console's Live sessions (live::ShutdownBroker).
void ShutdownTunnel();

}  // namespace rex::xam::system_link
