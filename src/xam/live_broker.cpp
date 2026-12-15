// SPDX-License-Identifier: BSD-3-Clause
// Metal360 Live session broker client.
//
// REST protocol (JSON bodies, base = REX_LIVE_API_URL, T = title id as 8 upper-case hex digits,
// K = XNKID as 16 lower-case hex digits; hex is read in either case):
//   POST   {base}/v1/titles/T/sessions          create; 200/201 {"session_id": K, ...}
//   POST   {base}/v1/titles/T/sessions/search   {"max_results", "room"?, "proc_index"}
//                                               -> 200 {"sessions": [session, ...]}
//   GET    {base}/v1/titles/T/sessions/K        -> 200 session
//   PATCH  {base}/v1/titles/T/sessions/K        slots, flags, host_ip, "state"?
//   DELETE {base}/v1/titles/T/sessions/K
// A session is {"xnkid", "xnkey", "host_ip", "host_port", "flags", "max_public", "max_private",
// "filled_public", "filled_private", "gamertag"}.
#include "xam/live_broker.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>

#include <inja/third_party/include/nlohmann/json.hpp>

#include "xam/categories.h"

#if !defined(_WIN32)
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace rex::xam::live {

using json = nlohmann::json;

namespace {

std::string EnvString(const char* name) {
  const char* value = std::getenv(name);
  return value ? std::string(value) : std::string();
}

void Put32(uint8_t* out, uint32_t value) {
  out[0] = uint8_t(value >> 24);
  out[1] = uint8_t(value >> 16);
  out[2] = uint8_t(value >> 8);
  out[3] = uint8_t(value);
}

std::string IpString(const uint8_t ip[4]) {
  char text[16];
  std::snprintf(text, sizeof(text), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
  return text;
}

bool ParseIp(const std::string& text, uint8_t out[4]) {
  unsigned a, b, c, d;
  char tail;
  if (std::sscanf(text.c_str(), "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4 || a > 255 ||
      b > 255 || c > 255 || d > 255) {
    return false;
  }
  out[0] = uint8_t(a), out[1] = uint8_t(b), out[2] = uint8_t(c), out[3] = uint8_t(d);
  return true;
}

uint32_t U32(const json& object, const char* key) {
  auto it = object.find(key);
  return it != object.end() && it->is_number_unsigned() ? it->get<uint32_t>() : 0;
}

std::string Str(const json& object, const char* key) {
  auto it = object.find(key);
  return it != object.end() && it->is_string() ? it->get<std::string>() : std::string();
}

json SessionFields(const Session& session) {
  return {{"host_ip", IpString(session.host_ip)},
          {"host_port", session.host_port},
          {"flags", session.flags},
          {"max_public", session.max_public},
          {"max_private", session.max_private},
          {"filled_public", session.filled_public},
          {"filled_private", session.filled_private}};
}

// A broker session; nullopt when the ids or the address are missing or malformed.
std::optional<Session> ParseSession(const json& object) {
  if (!object.is_object()) {
    return std::nullopt;
  }
  Session session;
  if (!ParseHex(Str(object, "xnkid"), session.xnkid, 8) ||
      !ParseHex(Str(object, "xnkey"), session.xnkey, 16) ||
      !ParseIp(Str(object, "host_ip"), session.host_ip)) {
    return std::nullopt;
  }
  uint32_t port = U32(object, "host_port");
  session.host_port = port && port <= 0xFFFF ? uint16_t(port) : kDefaultHostPort;
  session.flags = U32(object, "flags");
  session.max_public = U32(object, "max_public");
  session.max_private = U32(object, "max_private");
  session.filled_public = U32(object, "filled_public");
  session.filled_private = U32(object, "filled_private");
  session.gamertag = SanitizeGamertag(Str(object, "gamertag"));
  return session;
}

bool Ok(const std::optional<HttpResponse>& response) {
  return response && response->status >= 200 && response->status < 300;
}

json ParseBody(const std::optional<HttpResponse>& response) {
  return Ok(response) ? json::parse(response->body, nullptr, false) : json();
}

}  // namespace

Config LoadConfigFromEnv() {
  Config config;
  config.api_url = EnvString("REX_LIVE_API_URL");
  while (!config.api_url.empty() && config.api_url.back() == '/') {
    config.api_url.pop_back();
  }
  config.room = SanitizeRoom(EnvString("REX_LIVE_ROOM"));
  config.gamertag = SanitizeGamertag(EnvString("REX_GAMERTAG"));
  return config;
}

const Config& ActiveConfig() {
  static const Config config = [] {
    Config loaded = LoadConfigFromEnv();
    if (loaded.enabled()) {
      REXXAM_INFO("[live] broker {} room '{}' gamertag '{}'", loaded.api_url, loaded.room,
                  loaded.gamertag);
    }
    return loaded;
  }();
  return config;
}

std::string SanitizeGamertag(std::string_view name) {
  std::string out;
  for (char c : name) {
    if (out.size() == 15)
      break;
    if (std::isalnum(static_cast<unsigned char>(c)) || (c == ' ' && !out.empty())) {
      out.push_back(c);
    }
  }
  while (!out.empty() && out.back() == ' ')
    out.pop_back();
  return out;
}

std::string SanitizeRoom(std::string_view room) {
  std::string out;
  for (char c : room) {
    if (out.size() == 32)
      break;
    if (std::isalnum(static_cast<unsigned char>(c)) || c == '-') {
      out.push_back(char(std::toupper(static_cast<unsigned char>(c))));
    }
  }
  return out;
}

uint32_t SigninState(const Config& config, uint32_t user_index, uint32_t local_state) {
  // Players 2 to 4 are offline-only profiles (see XamUserIsOnlineEnabled).
  if (config.enabled() && user_index == 0 && local_state == kSignedInLocally) {
    return kSignedInToLive;
  }
  return local_state;
}

bool PrivilegeGranted(uint32_t signin_state, uint32_t privilege, bool grant_local) {
  if (signin_state == kSignedInToLive) {
    return true;
  }
  // 254 multiplayer sessions, 252 communications, 251 communications with friends only.
  return grant_local && (privilege == 254 || privilege == 252 || privilege == 251);
}

uint64_t OnlineXuid(uint64_t offline_xuid) {
  return 0x0009000000000000ull | uint32_t(offline_xuid);
}

std::string Hex(const uint8_t* bytes, size_t size) {
  static const char kDigits[] = "0123456789abcdef";
  std::string out(size * 2, '0');
  for (size_t i = 0; i < size; ++i) {
    out[2 * i] = kDigits[bytes[i] >> 4];
    out[2 * i + 1] = kDigits[bytes[i] & 15];
  }
  return out;
}

bool ParseHex(std::string_view text, uint8_t* out, size_t size) {
  if (text.size() != size * 2)
    return false;
  auto nibble = [](char c) -> int {
    if (c >= '0' && c <= '9')
      return c - '0';
    c = char(std::tolower(static_cast<unsigned char>(c)));
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
  };
  for (size_t i = 0; i < size; ++i) {
    int hi = nibble(text[2 * i]), lo = nibble(text[2 * i + 1]);
    if (hi < 0 || lo < 0)
      return false;
    out[i] = uint8_t(hi << 4 | lo);
  }
  return true;
}

std::optional<HttpResponse> HttpRequest(std::string_view method, const std::string& url,
                                        const std::string& body, int timeout_ms) {
#if defined(__APPLE__)
  return AppleHttpRequest(method, url, body, timeout_ms);
#else
  return PosixHttpRequest(method, url, body, timeout_ms);
#endif
}

#if defined(_WIN32)
std::optional<HttpResponse> PosixHttpRequest(std::string_view, const std::string&,
                                             const std::string&, int) {
  // shortcut: no Windows transport yet, so Live stays offline there; add WinHTTP when needed.
  return std::nullopt;
}
#else
namespace {

using Clock = std::chrono::steady_clock;

struct Fd {
  int fd = -1;
  ~Fd() {
    if (fd >= 0)
      close(fd);
  }
};

int MsLeft(Clock::time_point deadline) {
  auto left =
      std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
  return left > 0 ? int(left) : 0;
}

bool WaitFor(int fd, short events, Clock::time_point deadline) {
  pollfd p{fd, events, 0};
  int left;
  while ((left = MsLeft(deadline)) > 0) {
    int r = poll(&p, 1, left);
    if (r > 0)
      return true;
    if (r < 0 && errno != EINTR)
      return false;
  }
  return false;
}

// Joins a chunked transfer-coding body; nullopt when it is cut short.
std::optional<std::string> Unchunk(std::string_view data) {
  std::string out;
  size_t pos = 0;
  while (true) {
    size_t eol = data.find("\r\n", pos);
    if (eol == std::string_view::npos)
      return std::nullopt;
    size_t size = std::strtoul(std::string(data.substr(pos, eol - pos)).c_str(), nullptr, 16);
    pos = eol + 2;
    if (size == 0)
      return out;
    if (pos + size > data.size())
      return std::nullopt;
    out.append(data.substr(pos, size));
    pos += size + 2;
  }
}

}  // namespace

std::optional<HttpResponse> PosixHttpRequest(std::string_view method, const std::string& url,
                                             const std::string& body, int timeout_ms) {
  const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
  constexpr std::string_view kHttpPrefix = "http://";
  if (url.compare(0, kHttpPrefix.size(), kHttpPrefix) != 0) {
    // shortcut: plain HTTP only; HTTPS off Apple platforms needs a TLS library.
    REXXAM_WARN("[live] {} needs TLS, which this platform's transport lacks", url);
    return std::nullopt;
  }
  size_t host_start = kHttpPrefix.size();
  size_t path_start = url.find('/', host_start);
  std::string authority = url.substr(host_start, path_start - host_start);
  std::string path = path_start == std::string::npos ? "/" : url.substr(path_start);
  std::string host = authority, port = "80";
  if (size_t colon = authority.rfind(':'); colon != std::string::npos) {
    host = authority.substr(0, colon);
    port = authority.substr(colon + 1);
  }

  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* resolved = nullptr;
  if (getaddrinfo(host.c_str(), port.c_str(), &hints, &resolved) != 0 || !resolved) {
    return std::nullopt;
  }
  std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> addresses(resolved, freeaddrinfo);

  Fd sock;
  sock.fd = socket(resolved->ai_family, resolved->ai_socktype, resolved->ai_protocol);
  if (sock.fd < 0)
    return std::nullopt;
  fcntl(sock.fd, F_SETFL, fcntl(sock.fd, F_GETFL) | O_NONBLOCK);
#if defined(SO_NOSIGPIPE)
  int one = 1;
  setsockopt(sock.fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
  if (connect(sock.fd, resolved->ai_addr, resolved->ai_addrlen) != 0) {
    if (errno != EINPROGRESS || !WaitFor(sock.fd, POLLOUT, deadline))
      return std::nullopt;
    int error = 0;
    socklen_t length = sizeof(error);
    if (getsockopt(sock.fd, SOL_SOCKET, SO_ERROR, &error, &length) != 0 || error != 0) {
      return std::nullopt;
    }
  }

  std::string request = std::string(method) + " " + path + " HTTP/1.1\r\nHost: " + authority +
                        "\r\nConnection: close\r\nAccept: application/json\r\n";
  if (!body.empty()) {
    request +=
        "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
  }
  request.append("\r\n").append(body);
#if defined(MSG_NOSIGNAL)
  constexpr int kSendFlags = MSG_NOSIGNAL;
#else
  constexpr int kSendFlags = 0;
#endif
  for (size_t sent = 0; sent < request.size();) {
    if (!WaitFor(sock.fd, POLLOUT, deadline))
      return std::nullopt;
    ssize_t n = send(sock.fd, request.data() + sent, request.size() - sent, kSendFlags);
    if (n < 0 && errno != EAGAIN && errno != EINTR)
      return std::nullopt;
    if (n > 0)
      sent += size_t(n);
  }

  std::string data, headers;  // headers: lower-cased, through the blank line
  size_t header_end = std::string::npos, content_length = std::string::npos;
  while (true) {
    if (header_end != std::string::npos && content_length != std::string::npos &&
        data.size() >= header_end + content_length) {
      break;
    }
    if (!WaitFor(sock.fd, POLLIN, deadline))
      return std::nullopt;
    char buffer[4096];
    ssize_t n = recv(sock.fd, buffer, sizeof(buffer), 0);
    if (n == 0)
      break;
    if (n < 0) {
      if (errno == EAGAIN || errno == EINTR)
        continue;
      return std::nullopt;
    }
    data.append(buffer, size_t(n));
    if (header_end == std::string::npos &&
        (header_end = data.find("\r\n\r\n")) != std::string::npos) {
      header_end += 4;
      headers = data.substr(0, header_end);
      std::transform(headers.begin(), headers.end(), headers.begin(),
                     [](unsigned char c) { return char(std::tolower(c)); });
      if (size_t at = headers.find("\r\ncontent-length:"); at != std::string::npos) {
        content_length = std::strtoul(headers.c_str() + at + 17, nullptr, 10);
      }
    }
  }
  if (header_end == std::string::npos)
    return std::nullopt;

  HttpResponse response;
  if (std::sscanf(data.c_str(), "HTTP/%*d.%*d %d", &response.status) != 1)
    return std::nullopt;
  std::string_view payload = std::string_view(data).substr(header_end);
  if (headers.find("transfer-encoding: chunked") != std::string::npos) {
    auto joined = Unchunk(payload);
    if (!joined)
      return std::nullopt;
    response.body = std::move(*joined);
  } else {
    if (content_length != std::string::npos && payload.size() < content_length)
      return std::nullopt;
    response.body = std::string(payload.substr(0, content_length));
  }
  return response;
}
#endif

Broker::Broker(Config config, uint32_t title_id, int timeout_ms, Transport transport)
    : config_(std::move(config)),
      title_id_(title_id),
      timeout_ms_(timeout_ms),
      transport_(transport) {}

Broker::~Broker() {
  Teardown();
}

std::string Broker::SessionsUrl() const {
  char title[9];
  std::snprintf(title, sizeof(title), "%08X", title_id_);
  return config_.api_url + "/v1/titles/" + title + "/sessions";
}

std::string Broker::SessionUrl(const uint8_t xnkid[8]) const {
  return SessionsUrl() + "/" + Hex(xnkid, 8);
}

std::optional<HttpResponse> Broker::Send(std::string_view method, const std::string& url,
                                         const std::string& body, int timeout_ms) {
  auto response = transport_(method, url, body, timeout_ms < 0 ? timeout_ms_ : timeout_ms);
  if (!response) {
    REXXAM_WARN("[live] {} {} failed: broker unreachable or timed out", method, url);
  } else if (response->status < 200 || response->status >= 300) {
    REXXAM_WARN("[live] {} {} returned HTTP {}", method, url, response->status);
  }
  return response;
}

bool Broker::Create(const Session& session, const std::vector<Context>& contexts,
                    const std::vector<Property>& properties) {
  json body = SessionFields(session);
  body["xnkid"] = Hex(session.xnkid, 8);
  body["xnkey"] = Hex(session.xnkey, 16);
  body["gamertag"] = session.gamertag;
  if (!config_.room.empty())
    body["room"] = config_.room;
  body["contexts"] = json::array();
  for (const auto& context : contexts) {
    body["contexts"].push_back({{"id", context.id}, {"value", context.value}});
  }
  body["properties"] = json::array();
  for (const auto& property : properties) {
    body["properties"].push_back(
        {{"id", property.id}, {"value", Hex(property.value.data(), property.value.size())}});
  }
  auto response = Send("POST", SessionsUrl(), body.dump());
  if (!Ok(response))
    return false;
  Remember(session);
  REXXAM_INFO("[live] published session {} ({} public, {} private slots)", Hex(session.xnkid, 8),
              session.max_public, session.max_private);
  return true;
}

std::vector<Session> Broker::Search(uint32_t max_results, uint32_t proc_index) {
  json body = {{"max_results", max_results}, {"proc_index", proc_index}};
  if (!config_.room.empty())
    body["room"] = config_.room;
  json reply = ParseBody(Send("POST", SessionsUrl() + "/search", body.dump()));
  std::vector<Session> sessions;
  if (reply.is_object() && reply.contains("sessions") && reply["sessions"].is_array()) {
    for (const auto& item : reply["sessions"]) {
      if (sessions.size() == max_results)
        break;
      if (auto session = ParseSession(item))
        sessions.push_back(std::move(*session));
    }
  }
  REXXAM_INFO("[live] search found {} session(s)", sessions.size());
  return sessions;
}

std::optional<Session> Broker::Get(const uint8_t xnkid[8]) {
  return ParseSession(ParseBody(Send("GET", SessionUrl(xnkid), {})));
}

bool Broker::Update(const Session& session, std::string_view state) {
  json body = SessionFields(session);
  if (!state.empty())
    body["state"] = state;
  if (!Ok(Send("PATCH", SessionUrl(session.xnkid), body.dump())))
    return false;
  Remember(session);  // only hosts write the record, so this console hosts it now (migration)
  return true;
}

bool Broker::Delete(const uint8_t xnkid[8]) {
  {
    std::lock_guard lock(hosted_mutex_);
    hosted_.erase(Hex(xnkid, 8));
  }
  return Ok(Send("DELETE", SessionUrl(xnkid), {}));
}

void Broker::Remember(const Session& session) {
  std::lock_guard lock(hosted_mutex_);
  hosted_[Hex(session.xnkid, 8)] = session;
}

void Broker::Teardown(int budget_ms) {
  std::map<std::string, Session> hosted;
  {
    std::lock_guard lock(hosted_mutex_);
    hosted.swap(hosted_);
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(budget_ms);
  auto ms_left = [&] {
    return int(std::chrono::duration_cast<std::chrono::milliseconds>(
                   deadline - std::chrono::steady_clock::now())
                   .count());
  };
  for (const auto& [id, mine] : hosted) {
    if (ms_left() <= 0) {
      REXXAM_WARN("[live] no time left to delete session {}; the broker expires it", id);
      continue;
    }
    // Unreadable (offline, gone) counts as ours: the DELETE is harmless then.
    auto current = ParseSession(ParseBody(Send("GET", SessionUrl(mine.xnkid), {}, ms_left())));
    if (current && (std::memcmp(current->host_ip, mine.host_ip, 4) != 0 ||
                    current->host_port != mine.host_port)) {
      continue;  // migrated to another host
    }
    if (ms_left() > 0 && Ok(Send("DELETE", SessionUrl(mine.xnkid), {}, ms_left()))) {
      REXXAM_INFO("[live] deleted session {} on exit", id);
    }
  }
}

namespace {
std::mutex active_broker_mutex;
// Never freed: guest threads hold the pointer, and a static destructor would run after logging
// and NSURLSession are gone.
Broker* active_broker = nullptr;
}  // namespace

Broker* ActiveBroker(uint32_t title_id) {
  if (!ActiveConfig().enabled())
    return nullptr;
  std::lock_guard lock(active_broker_mutex);
  if (!active_broker)
    active_broker = new Broker(ActiveConfig(), title_id);
  return active_broker;
}

void ShutdownBroker() {
  Broker* broker;
  {
    std::lock_guard lock(active_broker_mutex);
    broker = active_broker;
  }
  if (broker)
    broker->Teardown();
}

void BuildXnAddr(const uint8_t host_ip[4], uint16_t host_port, uint8_t out[kXnAddrSize]) {
  std::memset(out, 0, kXnAddrSize);
  std::memcpy(out + 0x00, host_ip, 4);  // ina
  std::memcpy(out + 0x04, host_ip, 4);  // inaOnline: where the System Link relay routes 3074
  out[0x08] = uint8_t(host_port >> 8);  // wPortOnline
  out[0x09] = uint8_t(host_port);
  std::memset(out + 0x0A, 0xCC, 6);  // abEnet; titles seed random numbers from it
}

void WriteSessionInfo(const Session& session, uint8_t out[kSessionInfoSize]) {
  std::memcpy(out, session.xnkid, 8);
  BuildXnAddr(session.host_ip, session.host_port, out + 8);
  std::memcpy(out + 8 + kXnAddrSize, session.xnkey, 16);
}

void ReadSessionInfo(const uint8_t info[kSessionInfoSize], Session& session) {
  const uint8_t* addr = info + 8;
  std::memcpy(session.xnkid, info, 8);
  bool online = addr[4] | addr[5] | addr[6] | addr[7];
  std::memcpy(session.host_ip, addr + (online ? 4 : 0), 4);
  uint16_t port = uint16_t(addr[8] << 8 | addr[9]);
  session.host_port = port ? port : kDefaultHostPort;
  std::memcpy(session.xnkey, info + 8 + kXnAddrSize, 16);
}

void WriteSearchResults(const std::vector<Session>& sessions, uint8_t* out,
                        uint32_t guest_address) {
  std::memset(out, 0, SearchResultsSize(uint32_t(sessions.size())));
  Put32(out, uint32_t(sessions.size()));
  Put32(out + 4, sessions.empty() ? 0 : guest_address + kSearchHeaderSize);
  for (size_t i = 0; i < sessions.size(); ++i) {
    const Session& s = sessions[i];
    uint8_t* result = out + kSearchHeaderSize + i * kSearchResultSize;
    WriteSessionInfo(s, result);
    Put32(result + 0x3C, s.max_public > s.filled_public ? s.max_public - s.filled_public : 0);
    Put32(result + 0x40, s.max_private > s.filled_private ? s.max_private - s.filled_private : 0);
    Put32(result + 0x44, s.filled_public);
    Put32(result + 0x48, s.filled_private);
    // cProperties, cContexts and their pointers stay zero: the broker does not echo them.
  }
}

}  // namespace rex::xam::live
