// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 ReXGlue Contributors. All rights reserved.

// XMA decode throughput and PCM regression lock: seeded frame streams through the real decoder,
// once directly and once through the async worker pool under concurrent kicks.

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <random>
#include <thread>
#include <vector>

#include "kernel/title_state.h"
#include "kernel/xma/context.h"
#include "kernel/xma/decoder.h"

#include "../kernel/kernel_fixture.h"

namespace {

using rex::u32;
using rex::u64;
using rex::u8;
using rex::kernel::XMA_CONTEXT_DATA;
using rex::kernel::XMAContext;

constexpr u32 kSeededPackets = 48;
constexpr u32 kRingBlocks = 16;
constexpr u32 kKickBase = 0x1940;

u32 AllocPhysicalZero(rex::kernel::GuestAddressSpace* memory, u32 size) {
  auto* heap = memory->LookupHeapByType(true, 4096);
  REQUIRE(heap != nullptr);
  u32 guest_addr = 0;
  REQUIRE(heap->Alloc(
      size, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &guest_addr));
  std::memset(memory->TranslateVirtual(guest_addr), 0, size);
  return guest_addr;
}

void WriteBits(u8* buf, u32 bit_offset, u32 value, u32 width) {
  for (u32 i = 0; i < width; ++i) {
    const u32 pos = bit_offset + i;
    const u8 mask = static_cast<u8>(1u << (7u - (pos & 7u)));
    if ((value >> (width - 1 - i)) & 1u) {
      buf[pos >> 3] |= mask;
    } else {
      buf[pos >> 3] &= static_cast<u8>(~mask);
    }
  }
}

// Packets of back-to-back frames with seeded lengths and payloads. Lengths swing between short and
// long so a short frame always follows bytes a longer one left in the decoder's scratch buffers.
std::vector<u8> SeededStream(u32 seed) {
  std::vector<u8> input(size_t{kSeededPackets} * XMAContext::kBytesPerPacket);
  std::mt19937 rng(seed);
  constexpr u32 kMinFrame = 64;
  for (u32 p = 0; p < kSeededPackets; ++p) {
    u8* packet = input.data() + size_t{p} * XMAContext::kBytesPerPacket;
    u32 bit = XMAContext::kBitsPerPacketHeader;  // header zero: first frame right after it
    while (bit + kMinFrame + 16 <= XMAContext::kBitsPerPacket) {
      const u32 room = XMAContext::kBitsPerPacket - bit;
      u32 length = kMinFrame + rng() % 3000;
      if (length > room) length = room;
      for (u32 b = bit + 15; b + 1 < bit + length; ++b) WriteBits(packet, b, rng() & 1, 1);
      WriteBits(packet, bit, length, XMAContext::kBitsPerFrameHeader);
      const bool more = bit + length + kMinFrame + 16 <= XMAContext::kBitsPerPacket;
      WriteBits(packet, bit + length - 1, more ? 1 : 0, 1);
      bit += length;
    }
  }
  return input;
}

// REX_XMA_BENCH_FILE points at raw XMA packets (a title's own audio, kept outside the repo) for a
// real-data throughput and before/after hash; without it the seeded stream is used.
std::vector<u8> BenchInput(bool& seeded) {
  const char* path = std::getenv("REX_XMA_BENCH_FILE");
  seeded = !path || !*path;
  if (seeded) return SeededStream(0x58AA2026);
  std::ifstream file(path, std::ios::binary);
  REQUIRE(file);
  std::vector<u8> input{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
  const size_t packets = std::min<size_t>(input.size() / XMAContext::kBytesPerPacket, 4095);
  REQUIRE(packets > 0);
  input.resize(packets * XMAContext::kBytesPerPacket);
  return input;
}

struct Voice {
  u32 ctx = 0;
  u32 in = 0;
  u32 out = 0;
  u32 packets = 0;
  u32 write_blocks = 0;  // last write offset seen
  u64 hash = 1469598103934665603ull;
  u64 bytes = 0;
  u64 nonzero = 0;
};

void LoadVoice(rex::kernel::GuestAddressSpace* memory, const Voice& v, bool stereo) {
  const std::array<u8, 64> zero{};
  XMA_CONTEXT_DATA init(zero.data());
  init.input_buffer_0_ptr = memory->GetPhysicalAddress(v.in);
  init.input_buffer_0_packet_count = v.packets;
  init.input_buffer_0_valid = 1;
  init.input_buffer_read_offset = XMAContext::kBitsPerPacketHeader;
  init.output_buffer_ptr = memory->GetPhysicalAddress(v.out);
  init.output_buffer_block_count = kRingBlocks;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 4;
  init.sample_rate = 3;
  init.is_stereo = stereo ? 1 : 0;
  init.Store(memory->TranslateVirtual(v.ctx));
}

// Hashes the blocks the last passes wrote and hands the ring back empty. A pass into an empty ring
// that writes nothing has run out of input (or stopped on a stream error), which ends the stream.
bool DrainVoice(rex::kernel::GuestAddressSpace* memory, Voice& v) {
  u8* ctx_ptr = memory->TranslateVirtual<u8*>(v.ctx);
  XMA_CONTEXT_DATA data(ctx_ptr);
  u32 blocks = (data.output_buffer_write_offset + kRingBlocks - v.write_blocks) % kRingBlocks;
  if (blocks == 0 && !data.output_buffer_valid) blocks = kRingBlocks;  // wrapped a full ring
  const u8* out = memory->TranslateVirtual<u8*>(v.out);
  for (u32 i = 0; i < blocks; ++i) {
    const u8* block = out + ((v.write_blocks + i) % kRingBlocks) * XMAContext::kOutputBytesPerBlock;
    for (u32 j = 0; j < XMAContext::kOutputBytesPerBlock; ++j) {
      v.hash = (v.hash ^ block[j]) * 1099511628211ull;
      v.nonzero += block[j] != 0;
    }
  }
  v.bytes += u64{blocks} * XMAContext::kOutputBytesPerBlock;
  v.write_blocks = data.output_buffer_write_offset;
  data.output_buffer_read_offset = data.output_buffer_write_offset;
  data.output_buffer_valid = 1;
  data.Store(ctx_ptr);
  return blocks == 0;
}

struct DirectResult {
  u64 hash;
  u64 bytes;
  u64 nonzero;
  double seconds;
};

void AllocVoiceBuffers(rex::kernel::GuestAddressSpace* memory, Voice& v, const std::vector<u8>& input,
                       bool stereo) {
  v.packets = static_cast<u32>(input.size() / XMAContext::kBytesPerPacket);
  v.in = AllocPhysicalZero(memory, static_cast<u32>(input.size()));
  v.out = AllocPhysicalZero(memory, kRingBlocks * XMAContext::kOutputBytesPerBlock);
  std::memcpy(memory->TranslateVirtual<u8*>(v.in), input.data(), input.size());
  LoadVoice(memory, v, stereo);
}

DirectResult DecodeDirect(rex::kernel::GuestAddressSpace* memory, const std::vector<u8>& input,
                          bool stereo) {
  Voice v;
  v.ctx = AllocPhysicalZero(memory, 64);
  AllocVoiceBuffers(memory, v, input, stereo);

  auto ctx = std::make_unique<XMAContext>();
  REQUIRE(ctx->Setup(0, memory, v.ctx) == 0);
  ctx->SetAllocated(true);
  const auto start = std::chrono::steady_clock::now();
  for (int pass = 0; pass < 100000; ++pass) {
    ctx->Enable();
    REQUIRE(ctx->Work());
    if (DrainVoice(memory, v)) break;
  }
  const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
  return {v.hash, v.bytes, v.nonzero, elapsed.count()};
}

// Recorded from the decoder before the zero-alloc hot path changes; any PCM drift fails here.
constexpr u64 kMonoHash = 0xad0e3ee67e0065a4ull;
constexpr u64 kStereoHash = 0x05ac71a9334e9126ull;

}  // namespace

REX_TEST_CASE("XMA decode of seeded streams matches the recorded PCM and reports throughput",
              "[apu][xma]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  bool seeded = true;
  const std::vector<u8> input = BenchInput(seeded);

  for (bool stereo : {false, true}) {
    const DirectResult r = DecodeDirect(memory, input, stereo);
    const double samples = static_cast<double>(r.bytes) / 2.0;
    std::printf("XMA %s: %llu PCM bytes (%llu nonzero), hash %016llx, %.2f ms, %.1f Msamples/s\n",
                stereo ? "stereo" : "mono", static_cast<unsigned long long>(r.bytes),
                static_cast<unsigned long long>(r.nonzero), static_cast<unsigned long long>(r.hash),
                r.seconds * 1e3, samples / r.seconds / 1e6);
    CHECK(r.nonzero > 0);
    if (seeded) CHECK(r.hash == (stereo ? kStereoHash : kMonoHash));
  }
}

REX_TEST_CASE("The XMA worker pool decodes many voices under double kicks to the same PCM",
              "[apu][xma][xma_async]") {
  constexpr u32 kVoices = 8;
  constexpr u32 kKickers = 2;
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  auto decoder = std::make_unique<rex::kernel::XMADecoder>(
      StateOf(fixture.GetRuntime()).GetFunctionDispatcher());
  REQUIRE(decoder->Setup() == rex::kernel::X_STATUS_SUCCESS);
  bool seeded = true;
  const std::vector<u8> input = BenchInput(seeded);

  std::array<Voice, kVoices> voices;
  for (u32 i = 0; i < kVoices; ++i) {
    Voice& v = voices[i];
    v.ctx = decoder->AllocateContext();
    REQUIRE(v.ctx != 0);
    AllocVoiceBuffers(memory, v, input, (i & 1) != 0);
  }

  // Each kicker owns alternate voices and kicks twice per round, so the second kick lands while a
  // worker is still decoding the first: it must neither be lost nor change the PCM.
  std::array<std::thread, kKickers> kickers;
  std::array<bool, kKickers> finished{};
  std::array<std::chrono::nanoseconds, kKickers> slowest_kick{};
  for (u32 k = 0; k < kKickers; ++k) {
    kickers[k] = std::thread([&, k] {
      for (int round = 0; round < 100000; ++round) {
        bool all_done = true;
        for (u32 i = k; i < kVoices; i += kKickers) {
          const u32 phys = memory->GetPhysicalAddress(voices[i].ctx);
          for (int kick = 0; kick < 2; ++kick) {
            const auto start = std::chrono::steady_clock::now();
            decoder->SignalContext(kKickBase, phys);
            slowest_kick[k] =
                std::max(slowest_kick[k], std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now() - start));
          }
        }
        for (u32 i = k; i < kVoices; i += kKickers) {
          decoder->BlockOnContext(voices[i].ctx, false);
          all_done &= DrainVoice(memory, voices[i]);
        }
        if (all_done) {
          finished[k] = true;
          return;
        }
      }
    });
  }
  for (auto& t : kickers) t.join();
  for (bool f : finished) CHECK(f);
  // A kick only marks the context pending; it should never wait out a decode in flight.
  const auto slowest = std::max(slowest_kick[0], slowest_kick[1]);
  std::printf("XMA pool: slowest kick %.1f us\n", slowest.count() / 1e3);

  for (bool stereo : {false, true}) {
    const DirectResult direct = DecodeDirect(memory, input, stereo);
    for (u32 i = stereo ? 1 : 0; i < kVoices; i += 2) {
      CHECK(voices[i].bytes == direct.bytes);
      CHECK(voices[i].hash == direct.hash);
    }
  }
}
