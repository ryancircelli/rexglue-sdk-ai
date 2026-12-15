/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include "xam/xam_state.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <format>
#include <string>
#include <limits>
#include <optional>
#include <stop_token>
#include <thread>
#include <utility>

#include <rex/logging/log_category.h>
#include <rex/memory/endian.h>
#include <rex/platform/socket.h>
#include <rex/platform.h>
#include "xam/socket_object.h"
#include "xam/categories.h"
#include "xam/system_link.h"
#include "xam/system_link_tunnel.h"

#include <rex/kernel/title_runtime.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/thread_state.h>
#include <rex/kernel/object/object_pin.h>
#include <rex/kernel/object/object_table.h>
#include <rex/platform/sync.h>

#if REX_PLATFORM_WIN32
#include <WinSock2.h>

#include <WS2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#endif

namespace rex::xam {

/** An overlapped receive and the references it holds until a joiner releases them. */
struct PendingReceive {
  kernel::IObjectTable* table = nullptr;      /**< The table that owns the socket. */
  kernel::ObjectPin pin;                      /**< The pin on the socket. */
  std::unique_ptr<rex::platform::Event> wake; /**< Set to end the wait of the thread. */
  ReceiveCompletion complete;                 /**< Called once with the outcome. */
  std::atomic<bool> completed = false;        /**< Set by the thread after complete. */
  std::jthread thread;                        /**< The thread that waits and receives. */
};

namespace {

using rex::platform::SocketReady;

constexpr u32 kFIONBIO = 0x8004667E;

int GetHostError() {
#if REX_PLATFORM_WIN32
  return WSAGetLastError();
#else
  return errno;
#endif
}

void SetHostError(int error) {
#if REX_PLATFORM_WIN32
  WSASetLastError(error);
#else
  errno = error;
#endif
}

#if REX_PLATFORM_WIN32
constexpr int kNoSocketsLeft = WSAEMFILE;
#else
constexpr int kNoSocketsLeft = EMFILE;
#endif

#if REX_PLATFORM_WIN32
void SetSendError(const SocketObject& /*sock*/) {}
#else
void SetSendError(const SocketObject& sock) {
  if (errno == EPIPE) {
    sockaddr_storage peer;
    i32 peer_len = sizeof(peer);
    errno = sock.socket.GetPeerName(reinterpret_cast<sockaddr*>(&peer), &peer_len) == 0 ? EPIPE
                                                                                        : ENOTCONN;
  }
}
#endif

rex::platform::SocketWait WaitOf(const SocketObject& sock, SocketReady ready) {
  return {sock.socket.GetHandle(), sock.event.get(), ready};
}

kernel::IObjectWaiter& HostWait() {
  return CurrentTitle().threads.GetObjectWaiter();
}

bool IsClosed(const SocketObject& sock) {
  if (!sock.closed) {
    return false;
  }
  if (sock.event) {
    sock.event->Set();
  }
  return true;
}

bool WaitToRetry(const SocketObject& sock, SocketReady ready) {
  if (sock.nonblocking || !rex::platform::IsSocketWouldBlock() || IsClosed(sock)) {
    return false;
  }
  const rex::platform::SocketWait wait = WaitOf(sock, ready);
  return HostWait().WaitHostSockets({&wait, 1}, std::chrono::milliseconds::max()) ==
             rex::platform::WaitResult::kSuccess &&
         !IsClosed(sock);
}

bool WaitConnected(const SocketObject& sock) {
  const rex::platform::SocketWait wait = WaitOf(sock, SocketReady::kWrite | SocketReady::kExcept);
  while (!IsClosed(sock) &&
         HostWait().WaitHostSockets({&wait, 1}, std::chrono::milliseconds::max()) ==
             rex::platform::WaitResult::kSuccess &&
         !IsClosed(sock)) {
    int error = 0;
    i32 error_len = sizeof(error);
    if (sock.socket.GetOption(SOL_SOCKET, SO_ERROR, &error, &error_len) != 0) {
      return false;
    }
    if (error != 0) {
      SetHostError(error);
      return false;
    }
    sockaddr_storage peer;
    i32 peer_len = sizeof(peer);
    if (sock.socket.GetPeerName(reinterpret_cast<sockaddr*>(&peer), &peer_len) == 0) {
      return true;
    }
  }
  return false;
}

sockaddr_in ToHost(const N_XSOCKADDR_IN& name) {
  sockaddr_in host{};
  host.sin_family = name.sin_family;
  host.sin_port = htons(name.sin_port);
  host.sin_addr.s_addr = htonl(name.sin_addr);
  return host;
}

sockaddr_in ToHost(const N_XSOCKADDR& name) {
  sockaddr_in host{};
  host.sin_family = name.address_family;
  std::memcpy(&host.sin_port, name.sa_data, sizeof(host.sin_port));
  std::memcpy(&host.sin_addr, name.sa_data + sizeof(host.sin_port), sizeof(host.sin_addr));
  return host;
}

// REX_NET_SYSTEM_LINK_TRACE=true logs the first 600 datagrams (sent and received) at info, for System Link debugging.
bool TraceDatagram() {
  static const bool on = [] {
    const char* value = std::getenv("REX_NET_SYSTEM_LINK_TRACE");
    return value && (std::strcmp(value, "true") == 0 || std::strcmp(value, "1") == 0);
  }();
  static std::atomic<int> left{600};
  return on && left.fetch_sub(1, std::memory_order_relaxed) > 0;
}

std::string Endpoint(u32 address, u16 port) {
  return std::format("{}.{}.{}.{}:{}", address >> 24, (address >> 16) & 0xFF, (address >> 8) & 0xFF, address & 0xFF,
                     port);
}

// With REX_INSTANCE set, a datagram from another copy on this host arrives from 127.0.0.1 and that
// copy's host port; report the copy's title address and the guest port it used instead. A peer on
// another device (system_link_tunnel.h) is reported as its 0.0.2.x stand-in.
void ToGuestSource(u32& address, u16& port, const u8* data, int length) {
  const std::string host = TraceDatagram() ? Endpoint(address, port) : std::string();
  if (auto tunnel = system_link::ActiveTunnel();
      tunnel && tunnel->ToGuestSource(address, port, data, size_t(length))) {
  } else if (system_link::LocalInstance() && address == system_link::kLoopbackAddress) {
    if (auto source = system_link::GuestEndpointOfHostPort(port)) {
      address = system_link::StandInAddress(system_link::InstanceAddress(source->instance));
      port = source->port;
    }
  }
  if (!host.empty()) {
    REXXAM_INFO("[system link] received from {} (title sees {})", host, Endpoint(address, port));
  }
}

void FromHost(const sockaddr_in& host, N_XSOCKADDR& name) {
  name.address_family = host.sin_family;
  std::memset(name.sa_data, 0, sizeof(name.sa_data));
  std::memcpy(name.sa_data, &host.sin_port, sizeof(host.sin_port));
  std::memcpy(name.sa_data + sizeof(host.sin_port), &host.sin_addr, sizeof(host.sin_addr));
}

void Finish(PendingReceive& receive, const ReceiveResult& result) {
  receive.complete(result);
  receive.completed.store(true, std::memory_order_release);
}

void ReceiveWhenReady(const std::stop_token& stop, const SocketObject& sock,
                      PendingReceive& receive, u8* buf, u32 buf_len, u32 flags) {
  const std::array waits{
      rex::platform::SocketWait{sock.socket.GetHandle(), sock.event.get(), SocketReady::kRead},
      rex::platform::SocketWait{sock.socket.GetHandle(), receive.wake.get(), SocketReady::kNone}};
  while (!stop.stop_requested() && !sock.closed) {
    ReceiveResult result = sock.TryRecvFrom(buf, buf_len, flags);
    if (!result.would_block) {
      Finish(receive, result);
      return;
    }
    if (rex::platform::WaitSockets(waits, false, std::chrono::milliseconds::max()) ==
        rex::platform::WaitResult::kFailed) {
      result.would_block = false;
      result.error = rex::platform::GetSocketError();
      Finish(receive, result);
      return;
    }
  }
}

void Join(PendingReceive& receive) {
  receive.thread.request_stop();
  receive.wake->Set();
  receive.thread.join();
  if (!receive.completed.load(std::memory_order_acquire)) {
    ReceiveResult result;
    result.canceled = true;
    receive.complete(result);
  }
  if (auto released = receive.table->Dereference(receive.pin); !released) {
    REXSYS_WARN("A finished socket receive kept its reference, {}", released.error().message);
  }
}

kernel::X_STATUS Prepare(SocketObject& sock) {
  sock.event = rex::platform::Event::CreateManualResetEvent(false);
  if (!sock.event || sock.socket.Prepare(sock.event.get()) != 0) {
    return kernel::X_STATUS_UNSUCCESSFUL;
  }
  return kernel::X_STATUS_SUCCESS;
}

void DisableNagle(SocketObject& object) {
  if (object.type == kXSockStream) {
    const i32 no_delay = 1;
    object.socket.SetOption(IPPROTO_TCP, TCP_NODELAY, &no_delay, sizeof(no_delay));
  }
}

}  // namespace

namespace {
struct SavedSocket {
  u8 af, type, proto, secure, nonblocking;
  u16 bound_port;
};

const bool kSocketRestoreRegistered = (kernel::RegisterXAMRestore(
    SocketObject::kTag,
    [](const std::vector<u8>& state) -> std::unique_ptr<kernel::IXAMObject> {
      SavedSocket saved;
      if (state.size() != sizeof(saved)) {
        return nullptr;
      }
      std::memcpy(&saved, state.data(), sizeof(saved));
      auto socket = std::make_unique<SocketObject>(SocketAddressFamily(saved.af),
                                                   SocketType(saved.type),
                                                   SocketProtocol(saved.proto));
      if (kernel::XFAILED(socket->Initialize())) {
        REXSYS_WARN("[savepoint] socket: no host socket again");
        return socket;  // the title sees socket errors, as after a network loss
      }
      socket->secure = saved.secure;
      socket->nonblocking = saved.nonblocking;
      socket->restore_bound_port = saved.bound_port;
      return socket;
    }), true);
}  // namespace

bool SocketObject::SaveState(std::vector<u8>& out) const {
  const SavedSocket saved{u8(af), u8(type), u8(proto), u8(secure), u8(nonblocking), bound_port};
  const auto* bytes = reinterpret_cast<const u8*>(&saved);
  out.insert(out.end(), bytes, bytes + sizeof(saved));
  return true;
}

void SocketObject::OnRestore() {
  if (!restore_bound_port) {
    return;
  }
  N_XSOCKADDR_IN name;
  name.sin_family = af;
  name.sin_port = restore_bound_port;
  name.sin_addr = 0;
  std::memset(name.x_sin_zero, 0, sizeof(name.x_sin_zero));
  if (kernel::XFAILED(Bind(&name, sizeof(name)))) {
    REXSYS_WARN("[savepoint] socket: port {} did not bind again", restore_bound_port);
  }
  restore_bound_port = 0;
}

void SocketObject::OnRetire() {
  Cancel();
  // CancelReceive needs the old guest buffers and the old ObjectTable. File restore invokes
  // OnRetire before replacing either and calls OnRestore after the table swap.
  CancelReceive();
  socket = {};
  bound_port = 0;
}

SocketObject::SocketObject(SocketAddressFamily af_in, SocketType type_in, SocketProtocol proto_in)
    : af(af_in), type(type_in), proto(proto_in) {}

SocketObject::~SocketObject() = default;

kernel::X_STATUS SocketObject::Initialize() {
  SocketProtocol native_proto = proto;
  if (native_proto == kXIPProtoVDP) {
    native_proto = kXIPProtoUDP;
  }

  socket = rex::platform::Socket::Create(af, type, native_proto);
  if (!socket.IsValid()) {
    return kernel::X_STATUS_UNSUCCESSFUL;
  }

  DisableNagle(*this);

  return Prepare(*this);
}

bool SocketObject::Cancel() {
  if (closed.exchange(true)) {
    return false;
  }
  if (event) {
    event->Set();
  }
  return true;
}

namespace {

enum class OptionType : u8 { kInt, kBool, kLinger, kDontLinger, kTimeout, kExclusive, kNoDelay };

struct OptionRule {
  u32 level;
  u32 name;
  OptionType type;
  bool read_only;
  i32 host_level;
  i32 host_name;
};

constexpr u32 kGuestSolSocket = 0xFFFF;
constexpr u32 kGuestProtocolTCP = 6;
constexpr u32 kGuestOptionSize = 4;

#if REX_PLATFORM_WIN32
using HostLinger = LINGER;
constexpr i32 kHostExclusive = SO_EXCLUSIVEADDRUSE;
#else
using HostLinger = struct linger;
constexpr i32 kHostExclusive = 0;
#endif

constexpr OptionRule kOptionRules[] = {
    {kGuestSolSocket, 0x0002, OptionType::kBool, true, SOL_SOCKET, SO_ACCEPTCONN},
    {kGuestSolSocket, 0x0004, OptionType::kBool, false, SOL_SOCKET, SO_REUSEADDR},
    {kGuestSolSocket, 0x0020, OptionType::kBool, false, SOL_SOCKET, SO_BROADCAST},
    {kGuestSolSocket, 0x0080, OptionType::kLinger, false, SOL_SOCKET, SO_LINGER},
    {kGuestSolSocket, ~static_cast<u32>(0x0080), OptionType::kDontLinger, false, SOL_SOCKET,
     SO_LINGER},
    {kGuestSolSocket, ~static_cast<u32>(0x0004), OptionType::kExclusive, false, SOL_SOCKET,
     kHostExclusive},
    {kGuestSolSocket, 0x1001, OptionType::kInt, false, SOL_SOCKET, SO_SNDBUF},
    {kGuestSolSocket, 0x1002, OptionType::kInt, false, SOL_SOCKET, SO_RCVBUF},
    {kGuestSolSocket, 0x1005, OptionType::kTimeout, false, SOL_SOCKET, SO_SNDTIMEO},
    {kGuestSolSocket, 0x1006, OptionType::kTimeout, false, SOL_SOCKET, SO_RCVTIMEO},
    {kGuestSolSocket, 0x1008, OptionType::kInt, true, SOL_SOCKET, SO_TYPE},
    {kGuestProtocolTCP, 0x0001, OptionType::kNoDelay, false, IPPROTO_TCP, TCP_NODELAY},
};

bool IsGuestLevel(u32 level) {
  return level == kGuestSolSocket || level == kGuestProtocolTCP;
}

const OptionRule* FindOption(u32 level, u32 optname) {
  for (const OptionRule& rule : kOptionRules) {
    if (rule.level == level && rule.name == optname) {
      return &rule;
    }
  }
  return nullptr;
}

#if REX_PLATFORM_WIN32
using HostTimeout = DWORD;

HostTimeout ToHostTimeout(u32 milliseconds) {
  return milliseconds;
}

u32 FromHostTimeout(HostTimeout timeout) {
  return timeout;
}
#else
using HostTimeout = timeval;

HostTimeout ToHostTimeout(u32 milliseconds) {
  timeval timeout{};
  timeout.tv_sec = static_cast<decltype(timeout.tv_sec)>(milliseconds / 1000);
  timeout.tv_usec = static_cast<decltype(timeout.tv_usec)>((milliseconds % 1000) * 1000);
  return timeout;
}

u32 FromHostTimeout(const HostTimeout& timeout) {
  return static_cast<u32>(timeout.tv_sec) * 1000 + static_cast<u32>(timeout.tv_usec) / 1000;
}
#endif

}  // namespace

kernel::X_STATUS SocketObject::SetOption(u32 level, u32 optname, void* optval_ptr, u32 optlen) {
  if (level == kGuestSolSocket && (optname == 0x5801 || optname == 0x5802)) {
    secure = false;
    return kernel::X_STATUS_SUCCESS;
  }

  if (optlen > kMaxSocketLength) {
    return kernel::X_STATUS_INVALID_PARAMETER;
  }
  if (!IsGuestLevel(level)) {
    return kernel::X_STATUS_INVALID_PARAMETER_1;
  }
  const OptionRule* rule = FindOption(level, optname);
  if (!rule || rule->read_only) {
    return kernel::X_STATUS_NOT_SUPPORTED;
  }
  if (optlen < kGuestOptionSize) {
    return kernel::X_STATUS_BUFFER_TOO_SMALL;
  }

  const u32 word = memory::load<be_u32>(static_cast<const u8*>(optval_ptr));
  int ret = 0;
  switch (rule->type) {
    case OptionType::kInt: {
      const i32 value = static_cast<i32>(word);
      ret = socket.SetOption(rule->host_level, rule->host_name, &value, sizeof(value));
      break;
    }
    case OptionType::kBool: {
      const i32 value = word != 0 ? 1 : 0;
      ret = socket.SetOption(rule->host_level, rule->host_name, &value, sizeof(value));
      break;
    }
    case OptionType::kNoDelay:
      break;
    case OptionType::kLinger:
    case OptionType::kDontLinger: {
      HostLinger value{};
      if (rule->type == OptionType::kLinger) {
        value.l_onoff = static_cast<decltype(value.l_onoff)>(word >> 16);
        value.l_linger = static_cast<decltype(value.l_linger)>(word & 0xFFFF);
      } else {
        value.l_onoff = word != 0 ? 0 : 1;
        value.l_linger = 0;
      }
      ret = socket.SetOption(rule->host_level, rule->host_name, &value, sizeof(value));
      break;
    }
    case OptionType::kTimeout: {
      const HostTimeout value = ToHostTimeout(word);
      ret = socket.SetOption(rule->host_level, rule->host_name, &value, sizeof(value));
      break;
    }
    case OptionType::kExclusive: {
#if REX_PLATFORM_WIN32
      const i32 value = word != 0 ? 1 : 0;
      ret = socket.SetOption(rule->host_level, rule->host_name, &value, sizeof(value));
#endif
      break;
    }
  }
  if (ret < 0) {
    return kernel::X_STATUS_UNSUCCESSFUL;
  }

  return kernel::X_STATUS_SUCCESS;
}

kernel::X_STATUS SocketObject::GetOption(u32 level, u32 optname, void* optval_ptr,
                                         u32* optlen) const {
  if (!IsGuestLevel(level)) {
    return kernel::X_STATUS_INVALID_PARAMETER_1;
  }
  const OptionRule* rule = FindOption(level, optname);
  if (!rule) {
    return kernel::X_STATUS_NOT_SUPPORTED;
  }
  if (*optlen < kGuestOptionSize) {
    return kernel::X_STATUS_BUFFER_TOO_SMALL;
  }

  u32 word = 0;
  int ret = 0;
  switch (rule->type) {
    case OptionType::kNoDelay:
      word = 1;
      break;
    case OptionType::kInt:
    case OptionType::kBool: {
      i32 value = 0;
      i32 length = sizeof(value);
      ret = socket.GetOption(rule->host_level, rule->host_name, &value, &length);
      word = rule->type == OptionType::kInt ? static_cast<u32>(value) : (value != 0 ? 1u : 0u);
      break;
    }
    case OptionType::kLinger:
    case OptionType::kDontLinger: {
      HostLinger value{};
      i32 length = sizeof(value);
      ret = socket.GetOption(rule->host_level, rule->host_name, &value, &length);
      if (rule->type == OptionType::kLinger) {
        word = (static_cast<u32>(value.l_onoff != 0 ? 1 : 0) << 16) |
               (static_cast<u32>(value.l_linger) & 0xFFFF);
      } else {
        word = value.l_onoff != 0 ? 0 : 1;
      }
      break;
    }
    case OptionType::kTimeout: {
      HostTimeout value{};
      i32 length = sizeof(value);
      ret = socket.GetOption(rule->host_level, rule->host_name, &value, &length);
      word = FromHostTimeout(value);
      break;
    }
    case OptionType::kExclusive: {
#if REX_PLATFORM_WIN32
      i32 value = 0;
      i32 length = sizeof(value);
      ret = socket.GetOption(rule->host_level, rule->host_name, &value, &length);
      word = value != 0 ? 1 : 0;
#endif
      break;
    }
  }
  if (ret < 0) {
    return kernel::X_STATUS_UNSUCCESSFUL;
  }

  memory::store<be_u32>(static_cast<u8*>(optval_ptr), word);
  *optlen = kGuestOptionSize;
  return kernel::X_STATUS_SUCCESS;
}

kernel::X_STATUS SocketObject::IOControl(u32 cmd, u8* arg_ptr) {
  if (cmd == kFIONBIO && arg_ptr) {
    u32 value = 0;
    std::memcpy(&value, arg_ptr, sizeof(value));
    nonblocking = value != 0;
    return kernel::X_STATUS_SUCCESS;
  }

  int ret = socket.IOCTL(cmd, arg_ptr);
  if (ret < 0) {
    return kernel::X_STATUS_UNSUCCESSFUL;
  }

  return kernel::X_STATUS_SUCCESS;
}

kernel::X_STATUS SocketObject::Connect(N_XSOCKADDR* name, u32 name_len) const {
  if (name_len < sizeof(XSOCKADDR_IN) || name_len > kMaxSocketLength) {
    return kernel::X_STATUS_UNSUCCESSFUL;
  }
  sockaddr_in host = ToHost(*name);
  if (auto instance = system_link::LocalInstance()) {
    // Another copy (or this one, 127.0.0.1) at its title address or its stand-in: its moved port on 127.0.0.1.
    const u32 address = system_link::PeerAddress(ntohl(host.sin_addr.s_addr));
    std::optional<u32> target = system_link::InstanceOfAddress(address);
    if (!target && address == system_link::kLoopbackAddress) target = instance;
    if (target) {
      host.sin_addr.s_addr = htonl(system_link::kLoopbackAddress);
      host.sin_port = htons(system_link::HostPort(*target, ntohs(host.sin_port)));
    }
  }
  if (auto tunnel = system_link::ActiveTunnel()) {
    if (auto peer = tunnel->ConnectEndpoint(ntohl(host.sin_addr.s_addr), ntohs(host.sin_port))) {
      host.sin_addr.s_addr = htonl(peer->address);
      host.sin_port = htons(peer->port);
    }
  }
  int ret = socket.Connect(reinterpret_cast<const sockaddr*>(&host), sizeof(host));
  if (ret < 0 && (nonblocking || !rex::platform::IsSocketWouldBlock() || !WaitConnected(*this))) {
    return kernel::X_STATUS_UNSUCCESSFUL;
  }

  return kernel::X_STATUS_SUCCESS;
}

kernel::X_STATUS SocketObject::Bind(N_XSOCKADDR_IN* name, u32 name_len) const {
  if (name_len < sizeof(XSOCKADDR_IN) || name_len > kMaxSocketLength) {
    return kernel::X_STATUS_UNSUCCESSFUL;
  }
  sockaddr_in host = ToHost(*name);
  if (auto instance = system_link::LocalInstance()) {
    // Only 127.0.0.1 exists on the host's loopback interface; the copies tell each other apart by
    // port instead.
    if (system_link::InstanceOfAddress(name->sin_addr)) {
      host.sin_addr.s_addr = htonl(system_link::kLoopbackAddress);
    }
    host.sin_port = htons(system_link::HostPort(*instance, name->sin_port));
  } else {
    host.sin_port = htons(system_link::SoloHostPort(name->sin_port));
  }
  u16 guest_port = name->sin_port;
  int ret = -1;
  if (auto instance = system_link::LocalInstance(); instance && type == kXSockDgram && !guest_port) {
    // An OS-picked port would reach the other copies from 127.0.0.1, which they read as themselves (Gears' game
    // socket): take a free port of this copy's block instead.
    sockaddr_in moved = host;
    for (u16 port = system_link::kFirstAnyPort; port >= system_link::kLastAnyPort && ret < 0; --port) {
      // HostPort records which guest port a slot carries: only for the port this socket gets.
      moved.sin_port = htons(system_link::AnyPortHostPort(*instance, port));
      if (socket.Bind(reinterpret_cast<const sockaddr*>(&moved), sizeof(moved)) == 0) {
        ret = 0;
        guest_port = port;
        system_link::HostPort(*instance, port);
      }
    }
  }
  if (ret < 0) {
    ret = socket.Bind(reinterpret_cast<const sockaddr*>(&host), sizeof(host));
  }
  if (ret < 0) {
#if REX_PLATFORM_WIN32
    const bool in_use = WSAGetLastError() == WSAEADDRINUSE;
#else
    const bool in_use = errno == EADDRINUSE;
#endif
    if (in_use) {
      const uint16_t port = ntohs(host.sin_port);
      system_link::NoteBindClash(port);
      REXXAM_ERROR("Network port {} is already in use by another program, probably another copy of this game; "
                   "close it and start this game again", port);
#if REX_PLATFORM_WIN32
      WSASetLastError(WSAEADDRINUSE);  // the guest's error code is read from this
#else
      errno = EADDRINUSE;
#endif
    }
    return kernel::X_STATUS_UNSUCCESSFUL;
  }
  bound_port = guest_port;

  return kernel::X_STATUS_SUCCESS;
}

kernel::X_STATUS SocketObject::GetName(N_XSOCKADDR* name) const {
  sockaddr_in host{};
  i32 host_len = sizeof(host);
  if (socket.GetLocalName(reinterpret_cast<sockaddr*>(&host), &host_len) < 0) {
    return kernel::X_STATUS_UNSUCCESSFUL;
  }
  if (host.sin_port == 0) {
    return kernel::X_STATUS_INVALID_PARAMETER_1;
  }
  // The port the title bound (or this copy picked for port 0), not the host port it was moved to.
  if (bound_port) {
    host.sin_port = htons(bound_port);
  }
  host.sin_addr.s_addr = 0;
  FromHost(host, *name);
  return kernel::X_STATUS_SUCCESS;
}

kernel::X_STATUS SocketObject::GetPeerName(N_XSOCKADDR* name) const {
  sockaddr_in host{};
  i32 host_len = sizeof(host);
  if (socket.GetPeerName(reinterpret_cast<sockaddr*>(&host), &host_len) < 0) {
    return kernel::X_STATUS_UNSUCCESSFUL;
  }
  FromHost(host, *name);
  return kernel::X_STATUS_SUCCESS;
}

kernel::X_STATUS SocketObject::Listen(int backlog) const {
  int ret = socket.Listen(backlog);
  if (ret < 0) {
    return kernel::X_STATUS_UNSUCCESSFUL;
  }

  return kernel::X_STATUS_SUCCESS;
}

kernel::X_HANDLE SocketObject::Accept(N_XSOCKADDR* name, int* name_len) {
  sockaddr_in n_sockaddr{};
  rex::platform::Socket connection;
  do {
    i32 n_name_len = sizeof(n_sockaddr);
    connection = socket.Accept(reinterpret_cast<sockaddr*>(&n_sockaddr), &n_name_len);
  } while (!connection.IsValid() && WaitToRetry(*this, SocketReady::kRead));
  if (!connection.IsValid()) {
    std::memset(name, 0, *name_len);
    *name_len = 0;
    return kernel::kXInvalidHandleValue;
  }

  FromHost(n_sockaddr, *name);
  *name_len = sizeof(XSOCKADDR_IN);

  kernel::IObjectTable& table = CurrentTitle().objects;
  Result<kernel::X_HANDLE> added =
      table.Emplace<SocketObject>(kernel::AddOptions{}, af, type, proto);
  if (!added) {
    connection = {};
    SetHostError(kNoSocketsLeft);
    return kernel::kXInvalidHandleValue;
  }
  const kernel::X_HANDLE handle = *added;
  auto accepted = table.Get<SocketObject>(handle);
  accepted->socket = std::move(connection);
  accepted->nonblocking = nonblocking;
  DisableNagle(*accepted);
  if (kernel::XFAILED(Prepare(*accepted))) {
    const int error = GetHostError();
    accepted = {};
    kernel::CloseOwned(table, handle);
    SetHostError(error);
    return kernel::kXInvalidHandleValue;
  }

  return handle;
}

int SocketObject::Shutdown(int how) const {
  return socket.Shutdown(how);
}

int SocketObject::Recv(u8* buf, u32 buf_len, u32 flags) const {
  if (buf_len > kMaxSocketLength) {
    return -1;
  }
  int ret;
  do {
    ret = socket.Recv(buf, static_cast<i32>(buf_len), static_cast<i32>(flags));
  } while (ret == -1 && WaitToRetry(*this, SocketReady::kRead));
  return ret;
}

int SocketObject::RecvFrom(u8* buf, u32 buf_len, u32 flags, N_XSOCKADDR_IN* from,
                           u32* from_len) const {
  if (buf_len > kMaxSocketLength) {
    return -1;
  }
  sockaddr_in nfrom{};
  i32 nfromlen = sizeof(sockaddr_in);
  int ret;
  do {
    nfromlen = sizeof(sockaddr_in);
    ret = socket.RecvFrom(buf, static_cast<i32>(buf_len), static_cast<i32>(flags),
                          reinterpret_cast<sockaddr*>(&nfrom), &nfromlen);
  } while (ret == -1 && WaitToRetry(*this, SocketReady::kRead));
  u32 from_address = ntohl(nfrom.sin_addr.s_addr);
  u16 from_port = ntohs(nfrom.sin_port);
  if (ret >= 0) {
    ToGuestSource(from_address, from_port, buf, ret);
  }
  if (from) {
    from->sin_family = nfrom.sin_family;
    from->sin_addr = from_address;
    from->sin_port = from_port;
    std::memset(from->x_sin_zero, 0, sizeof(from->x_sin_zero));
  }

  if (from_len) {
    *from_len = static_cast<u32>(nfromlen);
  }

  return ret;
}

ReceiveResult SocketObject::TryRecvFrom(u8* buf, u32 buf_len, u32 flags) const {
  ReceiveResult result;
  sockaddr_in nfrom{};
  i32 nfromlen = sizeof(nfrom);
  result.received =
      socket.RecvFrom(buf, static_cast<i32>(std::min(buf_len, kMaxSocketLength)),
                      static_cast<i32>(flags), reinterpret_cast<sockaddr*>(&nfrom), &nfromlen);
  if (result.received == -1) {
    result.would_block = rex::platform::IsSocketWouldBlock();
    result.error = rex::platform::GetSocketError();
    return result;
  }
  u32 from_address = ntohl(nfrom.sin_addr.s_addr);
  u16 from_port = ntohs(nfrom.sin_port);
  ToGuestSource(from_address, from_port, buf, result.received);
  result.from.sin_family = nfrom.sin_family;
  result.from.sin_addr = from_address;
  result.from.sin_port = from_port;
  std::memset(result.from.x_sin_zero, 0, sizeof(result.from.x_sin_zero));
  result.from_len = static_cast<u32>(nfromlen);
  return result;
}

bool SocketObject::StartReceive(kernel::IObjectTable& table, kernel::ObjectPin pin, u8* buf,
                                u32 buf_len, u32 flags, ReceiveCompletion complete) {
  std::lock_guard lock(receive_mutex);
  if (pending_receive) {
    if (!pending_receive->completed.load(std::memory_order_acquire)) {
      return false;
    }
    Join(*pending_receive);
    pending_receive.reset();
  }
  auto receive = std::make_unique<PendingReceive>();
  receive->wake = rex::platform::Event::CreateManualResetEvent(false);
  if (!receive->wake || !table.Reference(pin)) {
    return false;
  }
  receive->table = &table;
  receive->pin = std::move(pin);
  receive->complete = std::move(complete);
  PendingReceive& state = *receive;
  receive->thread = std::jthread([this, &state, buf, buf_len, flags](const std::stop_token& stop) {
    ReceiveWhenReady(stop, *this, state, buf, buf_len, flags);
  });
  pending_receive = std::move(receive);
  return true;
}

void SocketObject::CancelReceive() {
  std::lock_guard lock(receive_mutex);
  if (pending_receive) {
    Join(*pending_receive);
    pending_receive.reset();
  }
}

int SocketObject::Send(const u8* buf, u32 buf_len, u32 flags) const {
  if (buf_len > kMaxSocketLength) {
    return -1;
  }
  u32 sent = 0;
  while (true) {
    const int ret =
        socket.Send(buf + sent, static_cast<i32>(buf_len - sent), static_cast<i32>(flags));
    if (ret == -1) {
      if (WaitToRetry(*this, SocketReady::kWrite)) {
        continue;
      }
      SetSendError(*this);
      return sent > 0 ? static_cast<int>(sent) : -1;
    }
    sent += static_cast<u32>(ret);
    if (sent >= buf_len || nonblocking || type != kXSockStream) {
      return static_cast<int>(sent);
    }
  }
}

int SocketObject::SendTo(u8* buf, u32 buf_len, u32 flags, N_XSOCKADDR_IN* to, u32 to_len) const {
  if ((to && to_len < sizeof(XSOCKADDR_IN)) || buf_len > kMaxSocketLength) {
    return -1;
  }
  auto send = [&](const sockaddr_in* nto) {
    int ret;
    do {
      ret = socket.SendTo(buf, static_cast<i32>(buf_len), static_cast<i32>(flags),
                          reinterpret_cast<const sockaddr*>(nto),
                          nto ? static_cast<i32>(sizeof(*nto)) : 0);
    } while (ret == -1 && WaitToRetry(*this, SocketReady::kWrite));
    if (TraceDatagram()) {
      REXXAM_INFO("[system link] socket of guest port {} sent {} bytes to {} (title asked {}): {}", bound_port, buf_len,
                  nto ? Endpoint(ntohl(nto->sin_addr.s_addr), ntohs(nto->sin_port)) : std::string("its peer"),
                  to ? Endpoint(to->sin_addr, to->sin_port) : std::string("-"), ret);
    }
    return ret;
  };
  auto send_to = [&](u32 address, u16 port) {
    sockaddr_in nto{};
    nto.sin_family = AF_INET;
    nto.sin_port = htons(port);
    nto.sin_addr.s_addr = htonl(address);
    return send(&nto);
  };

  // The guest port a relayed datagram comes from: the bound one, else the host's (binding now if
  // the socket has none yet, so replies have somewhere to land).
  auto source_port = [&]() -> u16 {
    if (bound_port) {
      return bound_port;
    }
    sockaddr_in local{};
    i32 local_len = sizeof(local);
    if (socket.GetLocalName(reinterpret_cast<sockaddr*>(&local), &local_len) == 0 &&
        !local.sin_port) {
      // An unbound socket reports 0.0.0.0:0, which is the address to bind.
      socket.Bind(reinterpret_cast<const sockaddr*>(&local), local_len);
      local_len = sizeof(local);
      socket.GetLocalName(reinterpret_cast<sockaddr*>(&local), &local_len);
    }
    return ntohs(local.sin_port);
  };

  int ret;
  const auto instance = system_link::LocalInstance();
  const auto tunnel = to ? system_link::ActiveTunnel() : nullptr;
  std::optional<int> routed;
  if (tunnel) {
    routed = tunnel->Route(tunnel->relayed() ? source_port() : bound_port, to->sin_addr,
                           to->sin_port, buf, buf_len, send_to);
  }
  if (routed) {
    ret = *routed;
  } else if (!to) {
    ret = send(nullptr);
  } else if (!instance) {
    const sockaddr_in nto = ToHost(*to);
    ret = send(&nto);
  } else {
    const u32 address = system_link::PeerAddress(to->sin_addr);
    const u16 port = to->sin_port;
    std::optional<u32> target = system_link::InstanceOfAddress(address);
    if (!target && address == system_link::kLoopbackAddress) {
      // 127.0.0.1 is this copy itself.
      target = instance;
    }
    if (system_link::IsBroadcastAddress(address) && system_link::IsMappedPort(port)) {
      // The host does not hand a broadcast to other processes' sockets on loopback, so every
      // other copy also gets its own unicast copy.
      ret = send_to(address, port);
      for (u32 other = 0; other < system_link::kMaxInstances; ++other) {
        if (other != *instance &&
            send_to(system_link::kLoopbackAddress, system_link::HostPort(other, port)) >= 0) {
          ret = static_cast<int>(buf_len);
        }
      }
    } else if (target) {
      ret = send_to(system_link::kLoopbackAddress, system_link::HostPort(*target, port));
    } else {
      ret = send_to(address, port);
    }
  }
  if (tunnel && !routed && system_link::IsBroadcastAddress(to->sin_addr) &&
      system_link::IsMappedPort(to->sin_port) &&
      tunnel->FanOut(tunnel->relayed() ? source_port() : bound_port, to->sin_port, buf, buf_len,
                     send_to)) {
    ret = static_cast<int>(buf_len);
  }
  if (ret == -1) {
    SetSendError(*this);
  }
  return ret;
}

void ShutdownSockets(kernel::IObjectTable& table) {
  for (auto& sock : table.All<SocketObject>()) {
    sock->CancelReceive();
    sock->Shutdown(2);
  }
  system_link::ShutdownTunnel();
}

}  // namespace rex::xam
