// SPDX-License-Identifier: BSD-3-Clause
// System Link between devices: "M360" framing, peer lists, two simulated consoles talking on
// loopback, directly (REX_SYSTEM_LINK_PEERS) and through an in-process relay
// (REX_SYSTEM_LINK_RELAY), and a title socket going through the tunnel.
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "rex_test.h"

#include <rex/platform/socket.h>
#include <rex/platform/sync.h>
#include "xam/socket_object.h"
#include "xam/system_link.h"
#include "xam/system_link_tunnel.h"

#if REX_PLATFORM_WIN32
#include <WinSock2.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace sl = rex::xam::system_link;
using Packet = std::vector<uint8_t>;

namespace {

constexpr uint32_t kLoopback = 0x7F000001;

// A non-blocking UDP socket on 127.0.0.1 at a port the OS picks: one guest port of a simulated
// console.
struct UdpSocket {
  rex::platform::Socket socket = rex::platform::Socket::Create(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  std::unique_ptr<rex::platform::Event> event = rex::platform::Event::CreateManualResetEvent(false);
  uint16_t port = 0;

  UdpSocket() {
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(kLoopback);
    int length = sizeof(local);
    REQUIRE(socket.Bind(reinterpret_cast<const sockaddr*>(&local), sizeof(local)) == 0);
    REQUIRE(socket.GetLocalName(reinterpret_cast<sockaddr*>(&local), &length) == 0);
    REQUIRE(socket.Prepare(event.get()) == 0);
    port = ntohs(local.sin_port);
  }

  int SendTo(const Packet& data, uint32_t address, uint16_t to_port) const {
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(to_port);
    to.sin_addr.s_addr = htonl(address);
    return socket.SendTo(data.data(), int(data.size()), 0, reinterpret_cast<const sockaddr*>(&to),
                         sizeof(to));
  }
  // What the title's socket would send through: the payload as is, to a real address.
  sl::Tunnel::SendRaw Raw(const Packet& data) const {
    return
        [this, data](uint32_t address, uint16_t to_port) { return SendTo(data, address, to_port); };
  }

  struct Received {
    Packet data;
    uint32_t address = 0;
    uint16_t port = 0;
  };
  // Waits up to 3 seconds for a datagram.
  std::optional<Received> Receive() const {
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    Packet buffer(2048);
    while (std::chrono::steady_clock::now() < give_up) {
      sockaddr_in sender{};
      int sender_size = sizeof(sender);
      const int got = socket.RecvFrom(buffer.data(), int(buffer.size()), 0,
                                      reinterpret_cast<sockaddr*>(&sender), &sender_size);
      if (got >= 0) {
        buffer.resize(size_t(got));
        return Received{buffer, ntohl(sender.sin_addr.s_addr), ntohs(sender.sin_port)};
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return std::nullopt;
  }
};

Packet Payload(const std::string& text, const sl::Tunnel& node) {
  Packet data(text.begin(), text.end());
  // Titles put their XNADDR in discovery and join packets; the peer learns the node id from it.
  uint8_t xnaddr[sl::kXnAddrBytes];
  node.FillXnAddr(xnaddr);
  data.insert(data.end(), xnaddr, xnaddr + sizeof(xnaddr));
  return data;
}

Packet XnAddr(const sl::Tunnel& node) {
  Packet xnaddr(sl::kXnAddrBytes);
  node.FillXnAddr(xnaddr.data());
  return xnaddr;
}

// What the title sees for a datagram: its bytes and the guest source after the tunnel's mapping.
struct Seen {
  Packet data;
  uint32_t address;
  uint16_t port;
};
Seen ReceiveAsTitle(const UdpSocket& socket, sl::Tunnel& node) {
  auto got = socket.Receive();
  REQUIRE(got);
  uint32_t address = got->address;
  uint16_t port = got->port;
  REQUIRE(node.ToGuestSource(address, port, got->data.data(), got->data.size()));
  return {got->data, address, port};
}

// A stand-in relay: numbers members 1, 2, ... by source endpoint and forwards frames between them
// with peer_slot set to the sender, as the Cloudflare room and UDP relays do.
class MockRelay {
 public:
  explicit MockRelay(uint32_t room_hash) : room_hash_(room_hash) {
    thread_ = std::jthread([this](const std::stop_token& stop) { Run(stop); });
  }
  uint16_t port() const { return socket_.port; }
  size_t members() const { return member_count_.load(); }
  size_t dropped() const { return dropped_.load(); }

 private:
  void Run(const std::stop_token& stop) {
    Packet buffer(65536);
    std::map<std::pair<uint32_t, uint16_t>, uint8_t> slots;
    std::map<uint8_t, std::pair<uint32_t, uint16_t>> members;
    while (!stop.stop_requested()) {
      sockaddr_in sender{};
      int sender_size = sizeof(sender);
      const int got = socket_.socket.RecvFrom(buffer.data(), int(buffer.size()), 0,
                                              reinterpret_cast<sockaddr*>(&sender), &sender_size);
      if (got < 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        continue;
      }
      const auto header = sl::ReadFrame(buffer.data(), size_t(got));
      if (!header || header->room_hash != room_hash_) {
        ++dropped_;
        continue;
      }
      const auto source = std::make_pair(ntohl(sender.sin_addr.s_addr), ntohs(sender.sin_port));
      auto [it, added] = slots.emplace(source, uint8_t(slots.size() + 1));
      if (added) {
        members[it->second] = source;
        member_count_ = members.size();
      }
      if (header->flags & sl::kFrameHello) {
        continue;
      }
      Packet frame(buffer.begin(), buffer.begin() + got);
      frame[5] = it->second;  // peer_slot: the sender
      for (const auto& [slot, member] : members) {
        const bool to_it =
            (header->flags & sl::kFrameBroadcast) ? slot != it->second : slot == header->peer_slot;
        if (to_it)
          socket_.SendTo(frame, member.first, member.second);
      }
    }
  }

  const uint32_t room_hash_;
  UdpSocket socket_;
  std::atomic<size_t> member_count_{0}, dropped_{0};
  std::jthread thread_;
};

}  // namespace

REX_TEST_CASE("M360 frames are laid out byte for byte", "[xam][system_link][tunnel]") {
  const uint8_t payload[]{'h', 'i'};
  uint8_t out[64];
  const size_t size = sl::WriteFrame({7, 3074, 14001, sl::kFrameBroadcast, 0x11223344}, payload, 2,
                                     out, sizeof(out));
  const Packet expected{'M',  '3',  '6',  '0',  1,    7,    0x0C, 0x02, 0x36,
                        0xB1, 0x01, 0x00, 0x11, 0x22, 0x33, 0x44, 'h',  'i'};
  CHECK(Packet(out, out + size) == expected);
  const auto header = sl::ReadFrame(out, size);
  REQUIRE(header);
  CHECK(header->peer_slot == 7);
  CHECK(header->src_port == 3074);
  CHECK(header->dst_port == 14001);
  CHECK(header->flags == sl::kFrameBroadcast);
  CHECK(header->room_hash == 0x11223344u);
  CHECK(sl::WriteFrame({}, payload, 2, out, 17) == 0);  // too small
  CHECK_FALSE(sl::ReadFrame(out, 15));
  out[4] = 2;
  CHECK_FALSE(sl::ReadFrame(out, size));  // other version
  out[4] = 1;
  out[0] = 'X';
  CHECK_FALSE(sl::ReadFrame(out, size));  // not a frame
}

REX_TEST_CASE("Room codes hash with FNV-1a, case-blind", "[xam][system_link][tunnel]") {
  CHECK(sl::RoomHash("") == 0x811C9DC5u);
  CHECK(sl::RoomHash("A") == 0xC40BF6CCu);
  CHECK(sl::RoomHash("a") == 0xC40BF6CCu);
  CHECK(sl::RoomHash("abcd-1234") == 0x634BC95Cu);
}

REX_TEST_CASE("Peer endpoints parse as host[:port]", "[xam][system_link][tunnel]") {
  CHECK(sl::ParseEndpoint("192.168.1.42", 3074) == sl::HostEndpoint{0xC0A8012A, 3074});
  CHECK(sl::ParseEndpoint(" 100.64.0.9:3075 ", 3074) == sl::HostEndpoint{0x64400009, 3075});
  CHECK_FALSE(sl::ParseEndpoint("1.2.3.4:0", 3074));
  CHECK_FALSE(sl::ParseEndpoint("1.2.3.4:x", 3074));
  CHECK_FALSE(sl::ParseEndpoint("1.2.3.4:70000", 3074));
  CHECK_FALSE(sl::ParseEndpoint("", 3074));
  CHECK_FALSE(sl::ParseEndpoint("1.2.3.4", 0));  // a relay needs its port
}

REX_TEST_CASE("The tunnel is off unless peers or a relay are set", "[xam][system_link][tunnel]") {
  unsetenv("REX_SYSTEM_LINK_PEERS");
  unsetenv("REX_SYSTEM_LINK_RELAY");
  CHECK_FALSE(sl::Tunnel::FromEnvironment());
  sl::ShutdownTunnel();
  CHECK_FALSE(sl::ActiveTunnel());
  setenv("REX_SYSTEM_LINK_PEERS", "192.168.1.42, 100.64.0.9:3075,,bad:port", 1);
  const auto options = sl::Tunnel::FromEnvironment();
  REQUIRE(options);
  CHECK(options->peers == std::vector<sl::HostEndpoint>{{0xC0A8012A, 3074}, {0x64400009, 3075}});
  CHECK_FALSE(options->relay);
  unsetenv("REX_SYSTEM_LINK_PEERS");
  sl::ShutdownTunnel();
}

REX_TEST_CASE("Tunnel stand-ins sit beside the copies' stand-ins", "[xam][system_link][tunnel]") {
  CHECK(sl::TunnelStandIn(1) == 0x00000201u);
  CHECK(sl::TunnelSlotOf(0x00000201u) == 1u);
  CHECK(sl::TunnelSlotOf(0x000002FEu) == 254u);
  CHECK_FALSE(sl::TunnelSlotOf(0x00000200u));
  CHECK_FALSE(sl::TunnelSlotOf(0x000002FFu));
  CHECK_FALSE(sl::TunnelSlotOf(0x00000102u));  // a local copy's stand-in
  CHECK(sl::PeerAddress(0x00000201u) == 0x00000201u);
  CHECK_FALSE(sl::InstanceOfAddress(sl::PeerAddress(0x00000201u)));
}

REX_TEST_CASE("Two consoles on a peer list find each other and play over port 3074",
              "[xam][system_link][tunnel]") {
  UdpSocket link_a, link_b;  // each console's guest port 3074
  sl::Tunnel a({.peers = {{kLoopback, link_b.port}}, .node_id = 0x1111});
  sl::Tunnel b({.peers = {{kLoopback, link_a.port}}, .node_id = 0x2222});

  // A searches: a broadcast to 255.255.255.255:3074 also goes to every listed peer.
  const Packet search = Payload("SEARCH", a);
  REQUIRE(a.FanOut(3074, 3074, search.data(), search.size(), link_a.Raw(search)));
  const Seen at_b = ReceiveAsTitle(link_b, b);
  CHECK(at_b.data == search);
  CHECK(at_b.address == sl::TunnelStandIn(1));  // 0.0.2.1
  CHECK(at_b.port == 3074);
  // B's title maps A's XNADDR to the same stand-in, and back (Halo 3 connects to it).
  CHECK(b.StandInOfXnAddr(XnAddr(a).data()) == sl::TunnelStandIn(1));
  uint8_t back[sl::kXnAddrBytes];
  REQUIRE(b.XnAddrOfStandIn(sl::TunnelStandIn(1), back));
  CHECK(Packet(back, back + sizeof(back)) == XnAddr(a));

  // B answers A's stand-in; A sees B as its own 0.0.2.1.
  const Packet reply = Payload("HOSTING", b);
  CHECK(b.Route(3074, at_b.address, at_b.port, reply.data(), reply.size(), link_b.Raw(reply)) ==
        int(reply.size()));
  const Seen at_a = ReceiveAsTitle(link_a, a);
  CHECK(at_a.data == reply);
  CHECK(at_a.address == sl::TunnelStandIn(1));
  CHECK(at_a.port == 3074);

  // Game traffic both ways, A addressing B by its node address from the XNADDR.
  const Packet move{'M', 'O', 'V', 'E'};
  CHECK(a.Route(3074, 0x7F022222, 3074, move.data(), move.size(), link_a.Raw(move)) == 4);
  CHECK(ReceiveAsTitle(link_b, b).data == move);
  const Packet shot{'S', 'H', 'O', 'T'};
  CHECK(b.Route(3074, sl::TunnelStandIn(1), 3074, shot.data(), shot.size(), link_b.Raw(shot)) == 4);
  const Seen shot_at_a = ReceiveAsTitle(link_a, a);
  CHECK(shot_at_a.data == shot);
  CHECK(shot_at_a.address == sl::TunnelStandIn(1));

  // Not tunnel addresses: left to the caller.
  CHECK_FALSE(a.Route(3074, 0xC0A80105, 3074, move.data(), move.size(), link_a.Raw(move)));
  CHECK_FALSE(
      a.Route(3074, sl::TunnelStandIn(9), 3074, move.data(), move.size(), link_a.Raw(move)));
  uint32_t address = 0xC0A80105;
  uint16_t port = 3074;
  CHECK_FALSE(a.ToGuestSource(address, port, move.data(), move.size()));
  CHECK(address == 0xC0A80105u);
}

REX_TEST_CASE("Two consoles in a relay room find each other and play over 3074, 14001 and 7777",
              "[xam][system_link][tunnel]") {
  MockRelay relay(sl::RoomHash("ABCD-1234"));
  std::map<uint16_t, UdpSocket> ports_a, ports_b;
  for (const uint16_t guest : sl::kLinkPorts) {
    ports_a[guest];
    ports_b[guest];
  }
  auto host_port = [](std::map<uint16_t, UdpSocket>& ports) {
    return [&ports](uint16_t guest) { return ports.at(guest).port; };
  };
  const sl::HostEndpoint relay_at{kLoopback, relay.port()};
  sl::Tunnel a({.relay = relay_at,
                .room_hash = sl::RoomHash("abcd-1234"),
                .node_id = 0x0A0A,
                .host_port = host_port(ports_a)});
  sl::Tunnel b({.relay = relay_at,
                .room_hash = sl::RoomHash("ABCD-1234"),
                .node_id = 0x0B0B,
                .host_port = host_port(ports_b)});
  const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (relay.members() < 2 && std::chrono::steady_clock::now() < give_up) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  REQUIRE(relay.members() == 2);  // both said hello

  const sl::Tunnel::SendRaw no_raw = [](uint32_t, uint16_t) {
    FAIL("a relayed datagram went out raw");
    return -1;
  };
  for (const uint16_t guest : sl::kLinkPorts) {
    INFO("guest port " << guest);
    const Packet search = Payload("FIND" + std::to_string(guest), a);
    REQUIRE(a.FanOut(guest, guest, search.data(), search.size(), no_raw));
    const Seen at_b = ReceiveAsTitle(ports_b.at(guest), b);
    CHECK(at_b.data == search);
    CHECK(sl::TunnelSlotOf(at_b.address));
    CHECK(at_b.port == guest);
    CHECK(b.StandInOfXnAddr(XnAddr(a).data()) == at_b.address);

    const Packet reply = Payload("HERE" + std::to_string(guest), b);
    CHECK(b.Route(guest, at_b.address, at_b.port, reply.data(), reply.size(), no_raw) ==
          int(reply.size()));
    const Seen at_a = ReceiveAsTitle(ports_a.at(guest), a);
    CHECK(at_a.data == reply);
    CHECK(sl::TunnelSlotOf(at_a.address));
    CHECK(at_a.address != at_b.address);  // the relay numbers each member once
    CHECK(at_a.port == guest);

    const Packet play{'P', 'L', 'A', 'Y', uint8_t(guest)};
    CHECK(a.Route(guest, at_a.address, guest, play.data(), play.size(), no_raw) == 5);
    const Seen play_at_b = ReceiveAsTitle(ports_b.at(guest), b);
    CHECK(play_at_b.data == play);
    CHECK(play_at_b.address == at_b.address);
  }
  CHECK(relay.dropped() == 0);  // both room codes hashed the same
}

REX_TEST_CASE("A title socket's broadcast reaches a listed peer and the reply shows its stand-in",
              "[xam][system_link][tunnel]") {
  UdpSocket friend_console;
  setenv("REX_SYSTEM_LINK_PEERS", ("127.0.0.1:" + std::to_string(friend_console.port)).c_str(), 1);
  sl::ShutdownTunnel();  // read the environment again
  {
    rex::xam::SocketObject title(rex::xam::kXAFInet, rex::xam::kXSockDgram, rex::xam::kXIPProtoUDP);
    REQUIRE(title.Initialize() == rex::kernel::X_STATUS_SUCCESS);
    title.nonblocking = true;

    uint8_t search[]{'S', 'E', 'A', 'R', 'C', 'H'};
    rex::xam::N_XSOCKADDR_IN to;
    to.sin_family = rex::xam::kXAFInet;
    to.sin_port = 3074;
    to.sin_addr = 0xFFFFFFFF;
    CHECK(title.SendTo(search, sizeof(search), 0, &to, sizeof(rex::xam::XSOCKADDR_IN)) == 6);
    const auto got = friend_console.Receive();
    REQUIRE(got);
    CHECK(got->data == Packet(search, search + sizeof(search)));

    // The friend answers from its 3074 port; the title sees 0.0.2.1:3074.
    REQUIRE(friend_console.SendTo({'H', 'I'}, kLoopback, got->port) == 2);
    rex::xam::ReceiveResult result;
    for (int tries = 0; tries < 1500; ++tries) {
      uint8_t buffer[16];
      result = title.TryRecvFrom(buffer, sizeof(buffer), 0);
      if (!result.would_block)
        break;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(result.received == 2);
    CHECK(result.from.sin_addr == sl::TunnelStandIn(1));
    CHECK(result.from.sin_port == 3074);

    // Unicast to the stand-in goes to the friend's real endpoint.
    uint8_t move[]{'M', 'O', 'V', 'E'};
    to.sin_addr = sl::TunnelStandIn(1);
    CHECK(title.SendTo(move, sizeof(move), 0, &to, sizeof(rex::xam::XSOCKADDR_IN)) == 4);
    const auto moved = friend_console.Receive();
    REQUIRE(moved);
    CHECK(moved->data == Packet(move, move + sizeof(move)));
  }
  unsetenv("REX_SYSTEM_LINK_PEERS");
  sl::ShutdownTunnel();
}
