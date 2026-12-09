// SPDX-License-Identifier: 0BSD

#pragma once

#if defined(__APPLE__)
#include <cstdint>
#include <vector>
namespace rex::gpu::v10::metal {
// Requested encode-thread state, initialized from metal_encode_thread (default false).
// CP latches requests after ending/draining the frame's encoders and committing its command buffer.
__attribute__((visibility("default"))) bool EncodeThreadRequested();
__attribute__((visibility("default"))) void RequestEncodeThread(bool on);
// Type-0 sequential register batching: same request/latch protocol, default false.
__attribute__((visibility("default"))) bool Type0BatchingRequested();
__attribute__((visibility("default"))) void RequestType0Batching(bool on);
// Master switch for the cmdcost optimizations (draw/const fast path, shared-memory
// upload fix, encode thread + xpass). Same request/latch protocol, default false.
__attribute__((visibility("default"))) bool CmdcostAllRequested();
__attribute__((visibility("default"))) void RequestCmdcostAll(bool on);
// Encode-thread no-sync: tile resolves and draw-pass transfers are recorded on
// the encode thread instead of draining it (metal_encode_nosync, env
// REX_METAL_ENCODE_NOSYNC=1). Same request/latch protocol, default false.
__attribute__((visibility("default"))) bool EncodeNosyncRequested();
__attribute__((visibility("default"))) void RequestEncodeNosync(bool on);
// Command-thread state early-outs (default false); same request/latch protocol.
__attribute__((visibility("default"))) bool RegEarlyOutRequested();
__attribute__((visibility("default"))) void RequestRegEarlyOut(bool on);
__attribute__((visibility("default"))) bool BindlessCacheRequested();
__attribute__((visibility("default"))) void RequestBindlessCache(bool on);
__attribute__((visibility("default"))) bool DrawConstsDirtyRequested();
__attribute__((visibility("default"))) void RequestDrawConstsDirty(bool on);
// Reads back the guest output (the image the game handed over before any overlay) of the live Metal presenter as
// R8 G8 B8 A8 rows, `stride` bytes apart. False when there is no presenter or no guest image yet. Call from a thread
// that is neither the UI thread nor the GPU thread.
__attribute__((visibility("default"))) bool CaptureGuestOutputRgba(uint32_t& width, uint32_t& height,
                                                                    uint32_t& stride,
                                                                    std::vector<uint8_t>& data);
}  // namespace rex::gpu::v10::metal
#endif
