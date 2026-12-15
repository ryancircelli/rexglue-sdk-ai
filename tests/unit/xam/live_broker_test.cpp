// SPDX-License-Identifier: BSD-3-Clause
// Metal360 Live broker client against an in-process loopback broker on 127.0.0.1.
#include "rex_test.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <inja/third_party/include/nlohmann/json.hpp>

#include "xam/live_broker.h"
#include "xam/system_link_tunnel.h"

using namespace rex::xam::live;
using rex::xam::kSessionInfoSize;
using json = nlohmann::json;

namespace {

int ListenLoopback(uint16_t* port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  REQUIRE(bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
  REQUIRE(listen(fd, 16) == 0);
  socklen_t length = sizeof(addr);
  getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &length);
  *port = ntohs(addr.sin_port);
  return fd;
}

// A broker that speaks the REST protocol in live_broker.cpp, one request per connection.
class LoopbackBroker {
 public:
  LoopbackBroker() {
    listen_fd_ = ListenLoopback(&port_);
    thread_ = std::thread([this] { Serve(); });
  }
  ~LoopbackBroker() {
    stop_ = true;
    thread_.join();
    close(listen_fd_);
  }

  std::string url() const { return "http://127.0.0.1:" + std::to_string(port_); }

  json Stored(const std::string& kid) {
    std::lock_guard lock(mutex_);
    for (auto& [title, sessions] : titles_) {
      if (sessions.count(kid))
        return sessions[kid];
    }
    return {};
  }
  std::vector<std::string> Requests() {
    std::lock_guard lock(mutex_);
    return requests_;
  }

 private:
  void Serve() {
    while (!stop_) {
      pollfd p{listen_fd_, POLLIN, 0};
      if (poll(&p, 1, 50) <= 0)
        continue;
      int fd = accept(listen_fd_, nullptr, nullptr);
      if (fd >= 0)
        Handle(fd);
    }
  }

  void Handle(int fd) {
    std::string data;
    size_t headers_end = std::string::npos;
    size_t length = 0;
    char buffer[4096];
    while (headers_end == std::string::npos || data.size() < headers_end + length) {
      ssize_t n = recv(fd, buffer, sizeof(buffer), 0);
      if (n <= 0)
        break;
      data.append(buffer, size_t(n));
      if (headers_end == std::string::npos &&
          (headers_end = data.find("\r\n\r\n")) != std::string::npos) {
        headers_end += 4;
        for (const char* key : {"Content-Length:", "content-length:"}) {
          if (size_t at = data.find(key); at != std::string::npos && at < headers_end) {
            length = std::strtoul(data.c_str() + at + std::strlen(key), nullptr, 10);
          }
        }
      }
    }
    std::string method = data.substr(0, data.find(' '));
    size_t path_start = method.size() + 1;
    std::string path = data.substr(path_start, data.find(' ', path_start) - path_start);
    json body = headers_end == std::string::npos
                    ? json()
                    : json::parse(data.substr(headers_end), nullptr, false);
    auto [status, reply] = Route(method, path, body);
    std::string text = reply.is_null() ? std::string() : reply.dump();
    std::string response =
        "HTTP/1.1 " + std::to_string(status) +
        " X\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(text.size()) +
        "\r\nConnection: close\r\n\r\n" + text;
    send(fd, response.data(), response.size(), 0);
    close(fd);
  }

  std::pair<int, json> Route(const std::string& method, const std::string& path, json body) {
    std::lock_guard lock(mutex_);
    requests_.push_back(method + " " + path);
    const std::string prefix = "/v1/titles/";
    if (path.rfind(prefix, 0) != 0)
      return {404, json::object()};
    std::string rest = path.substr(prefix.size());
    std::string title = rest.substr(0, rest.find('/'));
    rest = rest.substr(title.size());
    auto& sessions = titles_[title];
    if (method == "POST" && rest == "/sessions") {
      body["filled_public"] = 0;
      body["filled_private"] = 0;
      sessions[body["xnkid"]] = body;
      return {201, {{"session_id", body["xnkid"]}}};
    }
    if (method == "POST" && rest == "/sessions/search") {
      json found = json::array();
      std::string room = body.value("room", "");
      for (auto& [kid, session] : sessions) {
        if (session.value("room", "") != room)
          continue;
        if (found.size() >= body["max_results"].get<size_t>())
          break;
        found.push_back(session);
      }
      return {200, {{"sessions", found}}};
    }
    std::string kid = rest.substr(std::string("/sessions/").size());
    auto it = sessions.find(kid);
    if (it == sessions.end())
      return {404, {{"error", "not found"}}};
    if (method == "GET")
      return {200, it->second};
    if (method == "PATCH") {
      for (auto& [key, value] : body.items())
        it->second[key] = value;
      return {200, it->second};
    }
    if (method == "DELETE") {
      sessions.erase(it);
      return {204, nullptr};
    }
    return {405, json::object()};
  }

  int listen_fd_ = -1;
  uint16_t port_ = 0;
  std::atomic<bool> stop_{false};
  std::thread thread_;
  std::mutex mutex_;
  std::map<std::string, std::map<std::string, json>> titles_;
  std::vector<std::string> requests_;
};

std::vector<std::pair<const char*, Transport>> Transports() {
  std::vector<std::pair<const char*, Transport>> list = {{"posix", PosixHttpRequest}};
#if defined(__APPLE__)
  list.push_back({"nsurlsession", AppleHttpRequest});
#endif
  return list;
}

Config BrokerConfig(const std::string& url, const std::string& room) {
  Config config;
  config.api_url = url;
  config.room = room;
  return config;
}

Session HostSession(uint8_t seed) {
  Session session;
  for (int i = 0; i < 8; ++i)
    session.xnkid[i] = uint8_t(i == 0 ? 0 : seed + i);
  for (int i = 0; i < 16; ++i)
    session.xnkey[i] = uint8_t(0xA0 + seed + i);
  const uint8_t relay_ip[4] = {0, 0, 2, uint8_t(seed)};  // a relay stand-in address
  std::memcpy(session.host_ip, relay_ip, 4);
  session.flags = 0x9;  // host, matchmaking
  session.max_public = 4;
  session.max_private = 1;
  session.gamertag = "Host" + std::to_string(seed);
  return session;
}

constexpr uint32_t kTitle = 0x415608C3;

// Accepts every create without a network call, so a session is hosted; the rest goes to `Real`.
template <Transport Real>
std::optional<HttpResponse> AcceptCreates(std::string_view method, const std::string& url,
                                          const std::string& body, int timeout_ms) {
  if (method == "POST" && url.size() > 9 && url.compare(url.size() - 9, 9, "/sessions") == 0)
    return HttpResponse{201, "{}"};
  return Real(method, url, body, timeout_ms);
}

std::vector<std::pair<const char*, Transport>> CreateAcceptingTransports() {
  std::vector<std::pair<const char*, Transport>> list = {
      {"posix", AcceptCreates<PosixHttpRequest>}};
#if defined(__APPLE__)
  list.push_back({"nsurlsession", AcceptCreates<AppleHttpRequest>});
#endif
  return list;
}

using Millis = std::chrono::milliseconds;
Millis ElapsedSince(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration_cast<Millis>(std::chrono::steady_clock::now() - start);
}

}  // namespace

REX_TEST_CASE("Host create, client search, join, start, end and delete round trip",
              "[xam][live_broker]") {
  for (auto [name, transport] : Transports()) {
    INFO(name);
    LoopbackBroker server;
    Broker host(BrokerConfig(server.url(), ""), kTitle, 3000, transport);
    Broker client(BrokerConfig(server.url(), ""), kTitle, 3000, transport);

    Session session = HostSession(5);
    uint8_t host_info[kSessionInfoSize];
    WriteSessionInfo(session, host_info);
    REQUIRE(host.Create(session, {{0x800B, 2}}, {{0x10000001, {0xDE, 0xAD}}}));

    json stored = server.Stored(Hex(session.xnkid, 8));
    CHECK(stored["xnkid"] == "00060708090a0b0c");
    CHECK(stored["xnkey"] == "a5a6a7a8a9aaabacadaeafb0b1b2b3b4");
    CHECK(stored["host_ip"] == "0.0.2.5");
    CHECK(stored["host_port"] == 3074);
    CHECK(stored["flags"] == 9);
    CHECK(stored["max_public"] == 4);
    CHECK(stored["max_private"] == 1);
    CHECK(stored["gamertag"] == "Host5");
    CHECK_FALSE(stored.contains("room"));
    CHECK(stored["contexts"] == json::parse(R"([{"id":32779,"value":2}])"));
    CHECK(stored["properties"] == json::parse(R"([{"id":268435457,"value":"dead"}])"));

    // Search: the client rebuilds the host's XSESSION_INFO byte for byte.
    auto found = client.Search(8, 0);
    REQUIRE(found.size() == 1);
    uint8_t client_info[kSessionInfoSize];
    WriteSessionInfo(found[0], client_info);
    CHECK(std::memcmp(client_info, host_info, kSessionInfoSize) == 0);
    CHECK(found[0].gamertag == "Host5");

    // XNADDR: ina and inaOnline carry the relay address, wPortOnline 3074.
    const uint8_t* xnaddr = client_info + 8;
    const uint8_t expect_addr[10] = {0, 0, 2, 5, 0, 0, 2, 5, 0x0C, 0x02};
    CHECK(std::memcmp(xnaddr, expect_addr, 10) == 0);
    Session read_back;
    ReadSessionInfo(client_info, read_back);
    CHECK(std::memcmp(read_back.xnkid, session.xnkid, 8) == 0);
    CHECK(std::memcmp(read_back.xnkey, session.xnkey, 16) == 0);
    CHECK(std::memcmp(read_back.host_ip, session.host_ip, 4) == 0);
    CHECK(read_back.host_port == 3074);

    // The guest search buffer: header, then one result with the slot counts.
    std::vector<uint8_t> buffer(SearchResultsSize(1));
    WriteSearchResults(found, buffer.data(), 0x40001000);
    auto be32 = [&](size_t at) {
      return uint32_t(buffer[at]) << 24 | uint32_t(buffer[at + 1]) << 16 |
             uint32_t(buffer[at + 2]) << 8 | buffer[at + 3];
    };
    CHECK(be32(0) == 1);
    CHECK(be32(4) == 0x40001008);
    CHECK(std::memcmp(buffer.data() + 8, host_info, kSessionInfoSize) == 0);
    CHECK(be32(8 + 0x3C) == 4);  // open public
    CHECK(be32(8 + 0x40) == 1);  // open private
    CHECK(be32(8 + 0x44) == 0);  // filled public

    // Search by id.
    auto by_id = client.Get(session.xnkid);
    REQUIRE(by_id);
    WriteSessionInfo(*by_id, client_info);
    CHECK(std::memcmp(client_info, host_info, kSessionInfoSize) == 0);

    // Join, modify, start, end.
    session.filled_public = 1;
    session.max_public = 6;
    REQUIRE(host.Update(session, ""));
    by_id = client.Get(session.xnkid);
    REQUIRE(by_id);
    CHECK(by_id->filled_public == 1);
    CHECK(by_id->max_public == 6);
    REQUIRE(host.Update(session, "started"));
    CHECK(server.Stored(Hex(session.xnkid, 8))["state"] == "started");
    REQUIRE(host.Update(session, "ended"));
    CHECK(server.Stored(Hex(session.xnkid, 8))["state"] == "ended");

    // Delete.
    REQUIRE(host.Delete(session.xnkid));
    CHECK_FALSE(client.Get(session.xnkid));
    CHECK(client.Search(8, 0).empty());

    const std::string base = "/v1/titles/415608C3/sessions";
    CHECK(server.Requests() ==
          std::vector<std::string>{
              "POST " + base, "POST " + base + "/search", "GET " + base + "/00060708090a0b0c",
              "PATCH " + base + "/00060708090a0b0c", "GET " + base + "/00060708090a0b0c",
              "PATCH " + base + "/00060708090a0b0c", "PATCH " + base + "/00060708090a0b0c",
              "DELETE " + base + "/00060708090a0b0c", "GET " + base + "/00060708090a0b0c",
              "POST " + base + "/search"});
  }
}

REX_TEST_CASE("Room codes keep each group's sessions to itself", "[xam][live_broker]") {
  CHECK(SanitizeRoom(" abcd-2345!") == "ABCD-2345");
  for (auto [name, transport] : Transports()) {
    INFO(name);
    LoopbackBroker server;
    Broker friends_a(BrokerConfig(server.url(), "ABCD-2345"), kTitle, 3000, transport);
    Broker friends_b(BrokerConfig(server.url(), "WXYZ-6789"), kTitle, 3000, transport);
    Broker everyone(BrokerConfig(server.url(), ""), kTitle, 3000, transport);
    Broker other_title(BrokerConfig(server.url(), "ABCD-2345"), 0x4D5307E6, 3000, transport);
    REQUIRE(friends_a.Create(HostSession(1), {}, {}));
    REQUIRE(friends_b.Create(HostSession(2), {}, {}));
    REQUIRE(everyone.Create(HostSession(3), {}, {}));
    CHECK(server.Stored(Hex(HostSession(1).xnkid, 8))["room"] == "ABCD-2345");

    auto a = friends_a.Search(8, 0);
    REQUIRE(a.size() == 1);
    CHECK(a[0].host_ip[3] == 1);
    auto b = friends_b.Search(8, 0);
    REQUIRE(b.size() == 1);
    CHECK(b[0].host_ip[3] == 2);
    auto open = everyone.Search(8, 0);
    REQUIRE(open.size() == 1);
    CHECK(open[0].host_ip[3] == 3);
    CHECK(other_title.Search(8, 0).empty());
  }
}

REX_TEST_CASE("An unreachable or silent broker fails fast without crashing", "[xam][live_broker]") {
  // Refused: a port nothing listens on.
  uint16_t closed_port = 0;
  close(ListenLoopback(&closed_port));
  // Silent: the kernel accepts the connection but nobody ever answers.
  uint16_t silent_port = 0;
  int silent_fd = ListenLoopback(&silent_port);

  for (auto [name, transport] : Transports()) {
    INFO(name);
    for (uint16_t port : {closed_port, silent_port}) {
      Broker broker(BrokerConfig("http://127.0.0.1:" + std::to_string(port), ""), kTitle, 300,
                    transport);
      Session session = HostSession(9);
      auto start = std::chrono::steady_clock::now();
      CHECK_FALSE(broker.Create(session, {}, {}));
      CHECK(broker.Search(8, 0).empty());
      CHECK_FALSE(broker.Get(session.xnkid));
      CHECK_FALSE(broker.Update(session, "started"));
      CHECK_FALSE(broker.Delete(session.xnkid));
      auto elapsed = std::chrono::steady_clock::now() - start;
      CHECK(elapsed < std::chrono::seconds(4));  // five calls, each bounded by 300 ms
    }
  }
  close(silent_fd);

  Broker no_host(BrokerConfig("http://name.invalid", ""), kTitle, 300, PosixHttpRequest);
  CHECK(no_host.Search(8, 0).empty());
}

REX_TEST_CASE("Without REX_LIVE_API_URL the profile stays signed in locally",
              "[xam][live_broker]") {
  const char* saved = std::getenv("REX_LIVE_API_URL");
  std::string saved_value = saved ? saved : "";

  unsetenv("REX_LIVE_API_URL");
  Config offline = LoadConfigFromEnv();
  CHECK_FALSE(offline.enabled());
  CHECK(SigninState(offline, 0, kSignedInLocally) == kSignedInLocally);
  CHECK(SigninState(offline, 0, 0) == 0);

  setenv("REX_LIVE_API_URL", "http://127.0.0.1:9/", 1);
  setenv("REX_GAMERTAG", "  Big<Boss>!! Extra Long Name", 1);
  Config online = LoadConfigFromEnv();
  unsetenv("REX_GAMERTAG");
  if (saved) {
    setenv("REX_LIVE_API_URL", saved_value.c_str(), 1);
  } else {
    unsetenv("REX_LIVE_API_URL");
  }
  CHECK(online.api_url == "http://127.0.0.1:9");
  CHECK(online.gamertag == "BigBoss Extra L");
  CHECK(online.gamertag.size() <= 15);
  CHECK(SigninState(online, 0, kSignedInLocally) == kSignedInToLive);
  CHECK(SigninState(online, 1, kSignedInLocally) == kSignedInLocally);  // offline-only profile
  CHECK(SigninState(online, 0, 0) == 0);

  CHECK(OnlineXuid(0xB13EBABEBABEBABEull) == 0x00090000BABEBABEull);
  if (!saved) {
    CHECK(ActiveBroker(kTitle) == nullptr);
  }
}

REX_TEST_CASE("A Live player holds every privilege; a local profile only local play's",
              "[xam][live_broker]") {
  Config online;
  online.api_url = "http://127.0.0.1:9";
  const uint32_t live = SigninState(online, 0, kSignedInLocally);
  const uint32_t local = SigninState(online, 1, kSignedInLocally);
  REQUIRE(live == kSignedInToLive);
  // 247/246 user-created content: Minecraft refuses an "Online game" world without one of them.
  for (uint32_t privilege : {254u, 252u, 251u, 249u, 248u, 247u, 246u, 245u, 244u, 235u, 234u}) {
    INFO("privilege " << privilege);
    CHECK(PrivilegeGranted(live, privilege, true));
    CHECK(PrivilegeGranted(live, privilege, false));
  }
  for (uint32_t privilege : {254u, 252u, 251u}) {
    CHECK(PrivilegeGranted(local, privilege, true));
    CHECK_FALSE(PrivilegeGranted(local, privilege, false));
  }
  for (uint32_t privilege : {249u, 247u, 246u, 245u, 235u}) {
    CHECK_FALSE(PrivilegeGranted(local, privilege, true));
  }
  CHECK_FALSE(PrivilegeGranted(0, 247, true));
}

REX_TEST_CASE("Teardown deletes the sessions this console still hosts and no others",
              "[xam][live_broker]") {
  LoopbackBroker server;
  for (auto [name, transport] : Transports()) {
    INFO(name);
    Broker host(BrokerConfig(server.url(), ""), kTitle, 2000, transport);
    Broker other(BrokerConfig(server.url(), ""), kTitle, 2000, transport);
    Session hosted = HostSession(1), deleted = HostSession(2), migrated = HostSession(3);
    REQUIRE(host.Create(hosted, {}, {}));
    REQUIRE(host.Create(deleted, {}, {}));
    REQUIRE(host.Create(migrated, {}, {}));
    REQUIRE(host.Delete(deleted.xnkid));
    // The other console takes the third session over and writes its own address.
    Session taken = migrated;
    taken.host_ip[3] = 99;
    REQUIRE(other.Update(taken, "migrated"));

    auto start = std::chrono::steady_clock::now();
    host.Teardown();
    CHECK(ElapsedSince(start) < Millis(kTeardownBudgetMs + 200));
    CHECK_FALSE(host.Get(hosted.xnkid));
    auto still_up = host.Get(migrated.xnkid);
    REQUIRE(still_up);
    CHECK(still_up->host_ip[3] == 99);

    // Nothing left to delete: a second teardown sends nothing.
    size_t requests = server.Requests().size();
    host.Teardown();
    CHECK(server.Requests().size() == requests);
  }  // `other` now hosts the migrated session; its destructor deletes it
}

REX_TEST_CASE("Teardown and the destructor end within the budget when the broker never answers",
              "[xam][live_broker]") {
  // The kernel accepts the connection but nobody ever answers: the worst offline case.
  uint16_t silent_port = 0;
  int silent_fd = ListenLoopback(&silent_port);
  const std::string silent_url = "http://127.0.0.1:" + std::to_string(silent_port);
  for (auto [name, transport] : CreateAcceptingTransports()) {
    INFO(name);
    {
      Broker broker(BrokerConfig(silent_url, ""), kTitle, 5000, transport);
      REQUIRE(broker.Create(HostSession(4), {}, {}));
      REQUIRE(broker.Create(HostSession(5), {}, {}));
      auto start = std::chrono::steady_clock::now();
      broker.Teardown();
      CHECK(ElapsedSince(start) < Millis(kTeardownBudgetMs + 300));
    }
    auto start = std::chrono::steady_clock::now();
    {
      Broker broker(BrokerConfig(silent_url, ""), kTitle, 5000, transport);
      REQUIRE(broker.Create(HostSession(6), {}, {}));
      start = std::chrono::steady_clock::now();
    }  // ~Broker tears down
    CHECK(ElapsedSince(start) < Millis(kTeardownBudgetMs + 300));
  }
  close(silent_fd);
  // Title exit with no broker configured is a no-op.
  ShutdownBroker();
}

namespace sl = rex::xam::system_link;

REX_TEST_CASE("Relay reconnect delays double from 250 ms to an 8 s cap with 20% jitter",
              "[xam][live_broker][tunnel]") {
  CHECK(sl::ReconnectDelay(0, 20) == Millis(250));
  CHECK(sl::ReconnectDelay(0, 0) == Millis(200));
  CHECK(sl::ReconnectDelay(0, 40) == Millis(300));
  CHECK(sl::ReconnectDelay(1, 20) == Millis(500));
  CHECK(sl::ReconnectDelay(5, 20) == Millis(8000));
  CHECK(sl::ReconnectDelay(6, 20) == Millis(8000));
  CHECK(sl::ReconnectDelay(1000, 20) == Millis(8000));
  Millis worst{0};
  for (uint32_t attempt = 0; attempt < sl::kMaxRelayReconnects + 30; ++attempt) {
    for (uint32_t random : {0u, 7u, 20u, 40u, 41u, 0xFFFFFFFFu}) {
      const Millis delay = sl::ReconnectDelay(attempt, random);
      CHECK(delay >= Millis(200));
      CHECK(delay <= Millis(9600));
      if (attempt)
        CHECK(delay >= sl::ReconnectDelay(attempt - 1, random));
    }
    if (attempt < sl::kMaxRelayReconnects)
      worst += sl::ReconnectDelay(attempt, 40);
  }
  // The whole bounded run gives up within about a minute and a half.
  CHECK(worst < std::chrono::seconds(90));
}

REX_TEST_CASE("A tunnel whose relay sends fail keeps reconnecting and stops in under 200 ms",
              "[xam][live_broker][tunnel]") {
  // Sends to 255.255.255.255 without SO_BROADCAST fail, as on a dropped network.
  sl::Tunnel::Options options;
  options.relay = sl::HostEndpoint{0xFFFFFFFFu, 9};
  options.room_hash = sl::RoomHash("RECONNECT");
  options.node_id = 0x1234;
  for (Millis stop_after : {Millis(0), Millis(100), Millis(450), Millis(800)}) {
    INFO(stop_after.count());
    auto tunnel = std::make_unique<sl::Tunnel>(options);
    REQUIRE(tunnel->relayed());
    auto deadline = std::chrono::steady_clock::now() + Millis(1000);
    while (tunnel->relay_up() && std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(Millis(5));
    CHECK_FALSE(tunnel->relay_up());
    // A title send fails too, quickly, and stays failed while the relay is down.
    const uint8_t payload[4] = {1, 2, 3, 4};
    CHECK_FALSE(tunnel->FanOut(3074, 3074, payload, sizeof(payload), {}));
    std::this_thread::sleep_for(stop_after);  // inside the first, second or third backoff wait
    auto start = std::chrono::steady_clock::now();
    tunnel.reset();
    CHECK(ElapsedSince(start) < Millis(200));
  }
}

REX_TEST_CASE("A tunnel with a reachable relay stays up and sends its keepalive",
              "[xam][live_broker][tunnel]") {
  int relay = socket(AF_INET, SOCK_DGRAM, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  REQUIRE(bind(relay, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
  socklen_t length = sizeof(addr);
  getsockname(relay, reinterpret_cast<sockaddr*>(&addr), &length);

  sl::Tunnel::Options options;
  options.relay = sl::HostEndpoint{INADDR_LOOPBACK, ntohs(addr.sin_port)};
  options.room_hash = sl::RoomHash("KEEPALIVE");
  {
    sl::Tunnel tunnel(options);
    pollfd p{relay, POLLIN, 0};
    REQUIRE(poll(&p, 1, 2000) == 1);
    uint8_t frame[64];
    ssize_t got = recv(relay, frame, sizeof(frame), 0);
    REQUIRE(got == ssize_t(sl::kFrameHeaderSize));
    auto header = sl::ReadFrame(frame, size_t(got));
    REQUIRE(header);
    CHECK(header->flags == sl::kFrameHello);
    CHECK(header->room_hash == options.room_hash);
    CHECK(tunnel.relay_up());
  }
  close(relay);
}
