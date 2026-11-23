// SPDX-License-Identifier: 0BSD
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace rex::xam::online {

enum class Datagram { kTitle, kStun, kPunch };

Datagram Classify(uint16_t local_port, uint32_t ip, uint16_t port, const uint8_t* data, int size);

namespace relay {

struct BrokerStatus {
  enum State { kChecking, kWorking, kDown };
  std::string name;
  State state = kChecking;
  bool posted = false;
  int found = 0;
  bool operator==(const BrokerStatus&) const = default;
};

struct Status {
  bool active = false;
  std::array<BrokerStatus, 8> broker_list{};
  int brokers = 0;
  int brokers_up = 0;
  int brokers_failed = 0;
  int ports = 0;
  int port_count = 3;
  bool symmetric = false;
  int peers = 0;
  int peers_heard = 0;
  bool operator==(const Status&) const = default;
};

void Start(bool host, uint32_t code_ip, uint32_t public_ip);
void Stop();
void Shutdown();
Status Current();
uint64_t Version();
uint64_t TagSession();

}  // namespace relay
}  // namespace rex::xam::online
