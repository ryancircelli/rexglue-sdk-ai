// SPDX-License-Identifier: BSD-3-Clause
// Metal360 Live: an HTTP session broker standing in for Xbox Live matchmaking.
//
// REX_LIVE_API_URL names the broker (empty = offline, the default). REX_LIVE_ROOM scopes search to
// one room code and REX_GAMERTAG names player 1. The REST protocol is described in live_broker.cpp.
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <rex/platform.h>

#include "xam/session_info.h"

namespace rex::xam::live {

struct Config {
  std::string api_url;   // no trailing slash
  std::string room;      // sanitized room code, may be empty
  std::string gamertag;  // sanitized, may be empty
  bool enabled() const { return !api_url.empty(); }
};

// Reads REX_LIVE_API_URL, REX_LIVE_ROOM and REX_GAMERTAG now.
REX_XAM_API Config LoadConfigFromEnv();
// The process-wide config, read from the environment once.
REX_XAM_API const Config& ActiveConfig();

// Printable ASCII letters, digits and spaces, at most 15 characters.
REX_XAM_API std::string SanitizeGamertag(std::string_view name);
// Upper-case letters, digits and '-', at most 32 characters.
REX_XAM_API std::string SanitizeRoom(std::string_view room);

constexpr uint32_t kSignedInLocally = 1;
constexpr uint32_t kSignedInToLive = 2;
// The sign-in state player `user_index` reports: Live for player 1 while a broker is configured.
REX_XAM_API uint32_t SigninState(const Config& config, uint32_t user_index, uint32_t local_state);
// Whether a player in `signin_state` holds XPRIVILEGE_* `privilege`. A Live player is a full
// adult account and holds every privilege (Minecraft refuses an online world without user-created
// content, 247). A local profile holds only what local and split-screen play need (grant_local).
REX_XAM_API bool PrivilegeGranted(uint32_t signin_state, uint32_t privilege, bool grant_local);
// The online XUID (0x00090000xxxxxxxx) that stands for an offline profile XUID.
REX_XAM_API uint64_t OnlineXuid(uint64_t offline_xuid);

struct HttpResponse {
  int status = 0;
  std::string body;
};
// One HTTP request with a JSON body; nullopt when the broker cannot be reached in time.
REX_XAM_API std::optional<HttpResponse> HttpRequest(std::string_view method, const std::string& url,
                                                    const std::string& body, int timeout_ms);
// Plain-HTTP/1.1 transport over a TCP socket (no TLS); the transport off Apple platforms.
REX_XAM_API std::optional<HttpResponse> PosixHttpRequest(std::string_view method,
                                                         const std::string& url,
                                                         const std::string& body, int timeout_ms);
#if defined(__APPLE__)
// NSURLSession transport (HTTP and HTTPS); the transport on macOS and iOS.
REX_XAM_API std::optional<HttpResponse> AppleHttpRequest(std::string_view method,
                                                         const std::string& url,
                                                         const std::string& body, int timeout_ms);
#endif

constexpr uint16_t kDefaultHostPort = 3074;

struct Session {
  uint8_t xnkid[8] = {};
  uint8_t xnkey[16] = {};
  uint8_t host_ip[4] = {};  // network order, as in XNADDR
  uint16_t host_port = kDefaultHostPort;
  uint32_t flags = 0;
  uint32_t max_public = 0;
  uint32_t max_private = 0;
  uint32_t filled_public = 0;
  uint32_t filled_private = 0;
  std::string gamertag;
};

struct Context {
  uint32_t id = 0;
  uint32_t value = 0;
};

struct Property {
  uint32_t id = 0;
  std::vector<uint8_t> value;  // guest bytes as the title passed them
};

using Transport = std::optional<HttpResponse> (*)(std::string_view, const std::string&,
                                                  const std::string&, int);

// Title exit never waits on the broker longer than this, even offline.
constexpr int kTeardownBudgetMs = 500;

class REX_XAM_API Broker {
 public:
  Broker(Config config, uint32_t title_id, int timeout_ms = 5000,
         Transport transport = HttpRequest);
  // Runs Teardown, so a broker that goes away takes its hosted sessions with it.
  ~Broker();
  Broker(const Broker&) = delete;
  Broker& operator=(const Broker&) = delete;

  // Publishes a hosted session. False when the broker refused it or could not be reached.
  bool Create(const Session& session, const std::vector<Context>& contexts,
              const std::vector<Property>& properties);
  // Sessions of this title in this room; empty on any failure.
  std::vector<Session> Search(uint32_t max_results, uint32_t proc_index);
  std::optional<Session> Get(const uint8_t xnkid[8]);
  // Sends the slot counts, flags and host address, plus `state` when it is not empty.
  bool Update(const Session& session, std::string_view state);
  bool Delete(const uint8_t xnkid[8]);
  // Deletes the sessions this console still hosts (created or last updated here and not deleted),
  // all within `budget_ms`, so other players stop seeing a lobby whose host has left. A session
  // the broker now shows on another host (it migrated away) stays up.
  void Teardown(int budget_ms = kTeardownBudgetMs);

  const Config& config() const { return config_; }

 private:
  std::string SessionsUrl() const;
  std::string SessionUrl(const uint8_t xnkid[8]) const;
  // timeout_ms < 0 = the broker's own timeout.
  std::optional<HttpResponse> Send(std::string_view method, const std::string& url,
                                   const std::string& body, int timeout_ms = -1);
  void Remember(const Session& session);

  Config config_;
  uint32_t title_id_;
  int timeout_ms_;
  Transport transport_;
  std::mutex hosted_mutex_;
  std::map<std::string, Session> hosted_;  // by XNKID hex: the host fields this console last sent
};

// The broker for the running title, or nullptr while offline.
REX_XAM_API Broker* ActiveBroker(uint32_t title_id);
// Title exit: tears down the active broker's hosted sessions (bounded by kTeardownBudgetMs).
// The broker itself stays, since a guest thread may still hold it.
REX_XAM_API void ShutdownBroker();

std::string Hex(const uint8_t* bytes, size_t size);
// Fills `out` from exactly 2*size hex digits.
bool ParseHex(std::string_view text, uint8_t* out, size_t size);

// Guest (big-endian) layouts for search results and session details.
constexpr uint32_t kSearchHeaderSize = 8;
constexpr uint32_t kSearchResultSize = 0x5C;
constexpr uint32_t kLocalDetailsSize = 0x80;

// The XNADDR a broker session's host reports: ina and inaOnline both carry host_ip.
REX_XAM_API void BuildXnAddr(const uint8_t host_ip[4], uint16_t host_port,
                             uint8_t out[kXnAddrSize]);
// XSESSION_INFO: XNKID, host XNADDR, XNKEY.
REX_XAM_API void WriteSessionInfo(const Session& session, uint8_t out[kSessionInfoSize]);
// Reads an XSESSION_INFO; the host address is inaOnline, or ina when inaOnline is zero.
REX_XAM_API void ReadSessionInfo(const uint8_t info[kSessionInfoSize], Session& session);
// Bytes XSessionSearch needs for `count` results.
constexpr uint32_t SearchResultsSize(uint32_t count) {
  return kSearchHeaderSize + count * kSearchResultSize;
}
// Writes an XSESSION_SEARCHRESULT_HEADER and its results to `out`, which lives at guest address
// `guest_address` (the header points at the results that follow it).
REX_XAM_API void WriteSearchResults(const std::vector<Session>& sessions, uint8_t* out,
                                    uint32_t guest_address);

}  // namespace rex::xam::live
