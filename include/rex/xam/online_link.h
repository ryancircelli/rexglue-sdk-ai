// SPDX-License-Identifier: 0BSD
#pragma once

#include <cstdint>

#include <rex/platform.h>

#include <rex/xam/online_relay.h>

namespace rex::xam::online {

enum class Role { kNone, kHost, kJoin };
enum class State { kIdle, kPreparing, kReady, kFailed };
enum class Failure { kNone, kNoNetwork, kNoPublicAddress, kSameNetwork };

struct Report {
  State state = State::kIdle;
  Role role = Role::kNone;
  Failure failure = Failure::kNone;
  uint32_t lan_ip = 0;
  uint32_t public_ip = 0;
  uint32_t target_ip = 0;
  uint32_t router_ip = 0;
  uint32_t router_external_ip = 0;
  bool router_found = false;
  int ports_mapped = 0;
  int port_count = 3;
  uint16_t first_port = 31000;
  int upnp_error = 0;
  uint32_t conflict_ip = 0;
  bool stun_ok = false;
  uint16_t stun_local_port = 0;
  uint16_t stun_mapped_port = 0;
  bool double_nat = false;
  relay::Status relay{};
  uint64_t version = 0;
};

REX_XAM_API void Start(Role role, uint32_t target_ip);
REX_XAM_API void Stop();
REX_XAM_API void Shutdown();
REX_XAM_API Report Current();
REX_XAM_API uint64_t Version();
REX_XAM_API uint32_t PublicAddress();
REX_XAM_API uint32_t Target();
REX_XAM_API uint16_t FirstPort();
REX_XAM_API int PortCount();

}  // namespace rex::xam::online
