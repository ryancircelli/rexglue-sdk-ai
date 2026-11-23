// SPDX-License-Identifier: 0BSD
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <string>

// Internet-play settings. The workers run on host threads with no access to the title's settings
// object, so each value comes from a REX_NET_ONLINE_* environment variable with a default.
namespace rex::xam::online::config {

inline std::string Text(const char* name, const char* fallback) {
  const char* v = std::getenv(name);
  return (v && *v) ? std::string(v) : std::string(fallback);
}

inline bool Flag(const char* name, bool fallback) {
  const char* v = std::getenv(name);
  if (!v || !*v) {
    return fallback;
  }
  return !(v[0] == '0' || v[0] == 'f' || v[0] == 'F' || v[0] == 'n' || v[0] == 'N');
}

inline int Number(const char* name, int fallback) {
  const char* v = std::getenv(name);
  return (v && *v) ? std::atoi(v) : fallback;
}

inline std::string Brokers() {
  return Text("REX_NET_ONLINE_BROKERS",
              "broker.hivemq.com:1883,broker.emqx.io:1883,test.mosquitto.org:1883,"
              "broker.mqtt.cool:1883");
}
inline std::string Stun() {
  return Text("REX_NET_ONLINE_STUN",
              "stun.l.google.com:19302,stun.cloudflare.com:3478,stun1.l.google.com:19302,"
              "stun2.l.google.com:19302,stun3.l.google.com:19302,stun4.l.google.com:19302");
}
inline bool Punch() { return Flag("REX_NET_ONLINE_PUNCH", true); }
inline bool Trace() { return Flag("REX_NET_ONLINE_TRACE", false); }
inline bool Upnp() { return Flag("REX_NET_ONLINE_UPNP", true); }
inline int LeaseSeconds() { return Number("REX_NET_ONLINE_LEASE_S", 3600); }

}  // namespace rex::xam::online::config
