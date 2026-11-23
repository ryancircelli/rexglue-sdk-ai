// SPDX-License-Identifier: 0BSD
#pragma once

#include <cstddef>
#include <cstdint>

#include <rex/platform.h>

namespace rex::xam::system_link {

REX_XAM_API void RegisterTitleSocket(int64_t socket, uint16_t guest_port);
REX_XAM_API void UnregisterTitleSocket(int64_t socket);
REX_XAM_API bool FilterTitlePacket(uint16_t guest_port, uint32_t* ip, uint16_t* port, const uint8_t* data,
                       int size);
REX_XAM_API bool SendOnline(int64_t socket, uint32_t ip, uint16_t guest_port, uint16_t host_port,
                const uint8_t* data, size_t size, int flags, int* result);
REX_XAM_API void BroadcastOnline(int64_t socket, uint16_t guest_port, const uint8_t* data, size_t size,
                     int flags);

REX_XAM_API bool LastPeer(uint16_t guest_port, uint32_t* ip, int64_t* age_ms);
REX_XAM_API int64_t OpenSideSocket(uint16_t port, bool* bound);
REX_XAM_API void CloseSideSocket(int64_t socket);
REX_XAM_API int SideSend(int64_t socket, uint32_t ip, uint16_t port, const void* data, uint32_t size);
REX_XAM_API int SideReceive(int64_t socket, void* data, uint32_t capacity, uint32_t* ip,
                            uint16_t* port);
REX_XAM_API void PumpSideSocket();
REX_XAM_API int SendFromPort(uint16_t host_port, uint32_t ip, uint16_t port, const void* data,
                             size_t size);
REX_XAM_API void SeedInternetPeer(uint32_t ip, uint16_t guest_port, uint16_t host_port,
                                  uint64_t console);
REX_XAM_API bool HeardInternetPeer(uint32_t ip, uint16_t host_port, uint16_t* guest_port);
REX_XAM_API void ForgetInternetPeers();
REX_XAM_API void NameConsoleLan(uint32_t ip, uint64_t console, uint32_t lan_ip);
REX_XAM_API void MakeXnAddr(uint32_t ip, uint8_t out[36]);
REX_XAM_API void MakeOwnXnAddr(uint8_t out[36]);
REX_XAM_API void MakeTitleXnAddr(uint32_t ip, uint8_t out[36]);
REX_XAM_API uint32_t XnAddrToTitleIp(const uint8_t address[36]);

}  // namespace rex::xam::system_link
