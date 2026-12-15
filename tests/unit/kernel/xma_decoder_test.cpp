/**
 * @file        tests/unit/kernel/xma_decoder_test.cpp
 * @brief       XMA decoder worker lifetime
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <cstring>
#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "kernel/xma/context.h"
#include "kernel/xma/decoder.h"
#include "kernel/xma/packet.h"
#include "kernel/savepoint/savepoint_internal.h"
#include <rex/logging/logger.h>
#include <rex/ppc/mmio.h>
#include <rex/kernel/title_runtime.h>

#include "../kernel/kernel_fixture.h"
#if defined(__APPLE__)
#include <mach/mach.h>
#include <pthread.h>
#endif
#include "kernel/title_state.h"

using rex::kernel::X_STATUS;

REX_TEST_CASE("An XMA decoder destroyed without Shutdown stops its worker", "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto decoder = std::make_unique<rex::kernel::XMADecoder>(
      StateOf(fixture.GetRuntime()).GetFunctionDispatcher());
  REQUIRE(decoder->Setup() == rex::kernel::X_STATUS_SUCCESS);
  std::promise<void> destroyed;
  std::future<void> done = destroyed.get_future();
  std::thread([owned = std::move(decoder), signal = std::move(destroyed)]() mutable {
    owned.reset();
    signal.set_value();
  }).detach();
  CHECK(done.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
}

REX_TEST_CASE("An XMA decoder serves the APU block until it is destroyed", "[kernel][xma][mmio]") {
  rex::test::KernelFixture fixture;
  auto decoder = std::make_unique<rex::kernel::XMADecoder>(
      StateOf(fixture.GetRuntime()).GetFunctionDispatcher());
  REQUIRE(decoder->Setup() == rex::kernel::X_STATUS_SUCCESS);
  CHECK(rex::ppc::detail::mmio_slots[1].context == decoder.get());
  decoder.reset();
  CHECK(rex::ppc::detail::mmio_slots[1].context == nullptr);
}

namespace {

std::unique_ptr<rex::kernel::XMADecoder> MakeDecoder(rex::test::KernelFixture& fixture) {
  auto decoder = std::make_unique<rex::kernel::XMADecoder>(
      StateOf(fixture.GetRuntime()).GetFunctionDispatcher());
  REQUIRE(decoder->Setup() == rex::kernel::X_STATUS_SUCCESS);
  return decoder;
}

}  // namespace

REX_TEST_CASE("Releasing an XMA context twice leaves the released memory alone", "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto decoder = MakeDecoder(fixture);
  const rex::u32 context = decoder->AllocateContext();
  REQUIRE(context != 0);
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  decoder->ReleaseContext(context);
  *memory->TranslateVirtual<rex::u8*>(context) = 0x5A;
  decoder->ReleaseContext(context);
  CHECK(*memory->TranslateVirtual<rex::u8*>(context) == 0x5A);
}

REX_TEST_CASE("XMA file state restores allocated contexts before another voice can claim them",
              "[kernel][xma][savepoint]") {
  rex::test::KernelFixture fixture;
  auto decoder = MakeDecoder(fixture);
  const rex::u32 saved_context = decoder->AllocateContext();
  REQUIRE(saved_context != 0);
  decoder->Pause();
  rex::kernel::XMADecoder::SavepointState state;
  decoder->WriteRegister(rex::kernel::XMARegister::kNextContextIndex * 4, 17);
  REQUIRE(decoder->CaptureSavepoint(state));
  decoder->Resume();
  decoder->WriteRegister(rex::kernel::XMARegister::kNextContextIndex * 4, 7);
  decoder->ReleaseContext(saved_context);
  REQUIRE(rex::kernel::savepoint::RestoreXmaSavepoint(*decoder, state));
  CHECK_FALSE(decoder->IsPaused());
  CHECK(decoder->ReadRegister(rex::kernel::XMARegister::kCurrentContextIndex * 4) == 17);
  const rex::u32 next_context = decoder->AllocateContext();
  CHECK(next_context != 0);
  CHECK(next_context != saved_context);
}

REX_TEST_CASE("An XMA context call with a pointer outside the context array does nothing",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto decoder = MakeDecoder(fixture);
  decoder->ReleaseContext(0x1234);
  CHECK(decoder->BlockOnContext(0x1234, true));
  CHECK(decoder->BlockOnContext(0xFFFFFFFF, false));
}

REX_TEST_CASE("Two writes to the same unknown XMA register log one line", "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto decoder = MakeDecoder(fixture);
  rex::Logger* logger = &REX_LOGGER();
  REQUIRE(logger);
  rex::log::LogCaptureSink sink;
  auto sink_guard = logger->AddSink(sink);
  constexpr rex::u32 kUnknown = 0x601 * 4;
  decoder->WriteRegister(kUnknown, 3);
  decoder->WriteRegister(kUnknown, 3);
  decoder->WriteRegister(kUnknown + 4, 3);
  sink_guard.Reset();
  std::vector<rex::log::CapturedMessage> out;
  sink.CopySince(0, out);
  std::vector<std::string> unknown;
  for (const auto& message : out) {
    if (message.category == "apu" && message.text.find("unknown register") != std::string::npos) {
      unknown.push_back(message.text);
    }
  }
  REQUIRE(unknown.size() == 2);
  CHECK(unknown[0].find("0601") != std::string::npos);
  CHECK(unknown[1].find("0602") != std::string::npos);
}

REX_TEST_CASE("Signaling an XMA context outside the context array writes no register",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto decoder = MakeDecoder(fixture);
  constexpr rex::u32 kEnableBase = 0x1940;
  const rex::u32 array = decoder->GetContextArrayAddress();
  std::array<rex::u32, 10> before{};
  for (rex::u32 i = 0; i < before.size(); ++i) {
    before[i] = decoder->ReadRegister(kEnableBase + i * 4);
  }
  CHECK_FALSE(decoder->SignalContext(kEnableBase, UINT32_MAX));
  CHECK_FALSE(decoder->SignalContext(kEnableBase, array - 64));
  CHECK_FALSE(decoder->SignalContext(kEnableBase, array + 320 * 64));
  for (rex::u32 i = 0; i < before.size(); ++i) {
    CHECK(decoder->ReadRegister(kEnableBase + i * 4) == before[i]);
  }
  CHECK(decoder->SignalContext(0x1A40, array + 5 * 64));
}

REX_TEST_CASE("XMA packet walk follows the stream's skip chain", "[kernel][xma]") {
  using rex::kernel::xma::NextStreamPacket;
  std::array<rex::u8, 4> packet{};
  packet[3] = 0;  // next packet belongs to the same stream
  CHECK(NextStreamPacket(packet.data(), 2, 8) == 3);
  packet[3] = 2;  // two packets of other streams in between
  CHECK(NextStreamPacket(packet.data(), 2, 8) == 5);
  packet[3] = 0xFF;  // stream ends in this buffer
  CHECK(NextStreamPacket(packet.data(), 2, 8) == 8);
}

REX_TEST_CASE("Pausing an XMA decoder whose worker has stopped returns", "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto decoder = std::make_unique<rex::kernel::XMADecoder>(
      StateOf(fixture.GetRuntime()).GetFunctionDispatcher());
  REQUIRE(decoder->Setup() == rex::kernel::X_STATUS_SUCCESS);
  decoder->Shutdown();
  std::promise<void> paused;
  std::future<void> done = paused.get_future();
  std::thread([&decoder, signal = std::move(paused)]() mutable {
    decoder->Pause();
    signal.set_value();
  }).detach();
  REQUIRE(done.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  decoder->Resume();
}

namespace {

using rex::kernel::XMAContext;

void PutBits(rex::u8* packet, rex::u32 bit, rex::u32 count, rex::u32 value) {
  for (rex::u32 i = 0; i < count; ++i, ++bit) {
    if ((value >> (count - 1 - i)) & 1) packet[bit / 8] |= static_cast<rex::u8>(0x80 >> (bit % 8));
  }
}

// One frame that ends 10 bits before the packet end, its last bit saying another frame follows, so
// the next frame's 15-bit header starts in the last 10 bits. Returns that header's bit offset.
rex::u32 PutSplitHeaderPacket(rex::u8* packet) {
  const rex::u32 next_frame = XMAContext::kBitsPerPacket - 10;
  PutBits(packet, 32, 15, next_frame - 32);
  PutBits(packet, next_frame - 1, 1, 1);
  return next_frame;
}

// One context over guest memory with a two-packet input buffer 0 and an 8-block output buffer.
struct XmaContextRig {
  rex::test::KernelFixture fixture;
  rex::kernel::GuestAddressSpace* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  rex::u32 context_ptr = memory->SystemHeapAlloc(64);
  rex::u32 input = memory->SystemHeapAlloc(2 * XMAContext::kBytesPerPacket, 0x800,
                                           rex::kernel::kSystemHeapPhysical);
  rex::u32 output = memory->SystemHeapAlloc(8 * 256, 0x100, rex::kernel::kSystemHeapPhysical);
  XMAContext context;

  XmaContextRig() {
    REQUIRE(context.Setup(0, memory, context_ptr) == 0);
    context.SetAllocated(true);
    std::memset(Packet(0), 0, 2 * XMAContext::kBytesPerPacket);
  }
  rex::u8* Packet(rex::u32 index) {
    return memory->TranslateVirtual<rex::u8*>(input) + index * XMAContext::kBytesPerPacket;
  }
  rex::kernel::XMA_CONTEXT_DATA Data() {
    return rex::kernel::XMA_CONTEXT_DATA(memory->TranslateVirtual<rex::u8*>(context_ptr));
  }
  // Buffer 0 (packets packets) current and valid, buffer 1 empty and invalid, output valid.
  rex::kernel::XMA_CONTEXT_DATA Start(rex::u32 packets, rex::u32 read_offset) {
    const std::array<rex::u8, 64> zero{};
    rex::kernel::XMA_CONTEXT_DATA data(zero.data());
    data.input_buffer_0_ptr = memory->GetPhysicalAddress(input);
    data.input_buffer_0_packet_count = packets;
    data.input_buffer_0_valid = 1;
    data.input_buffer_1_ptr = memory->GetPhysicalAddress(input);
    data.output_buffer_ptr = memory->GetPhysicalAddress(output);
    data.output_buffer_block_count = 8;
    data.output_buffer_valid = 1;
    data.subframe_decode_count = 1;
    data.sample_rate = 3;
    data.input_buffer_read_offset = read_offset;
    return data;
  }
  void Work(rex::kernel::XMA_CONTEXT_DATA data) {
    data.Store(memory->TranslateVirtual<rex::u8*>(context_ptr));
    context.Enable();
    context.Work();
  }
};

}  // namespace

REX_TEST_CASE("XMA packet info counts a frame whose header continues in the next packet",
              "[kernel][xma]") {
  using rex::kernel::XMAContext;
  std::array<rex::u8, XMAContext::kBytesPerPacket> packet{};  // header 0: first frame at bit 32
  const rex::u32 next_frame = PutSplitHeaderPacket(packet.data());
  const rex::u32 first_size = next_frame - 32;
  const auto first = XMAContext::GetPacketInfo(packet.data(), 32);
  CHECK(first.frame_count == 2);
  CHECK(first.current_frame_size == first_size);
  CHECK_FALSE(first.IsLastFrameInPacket());  // was the last, so the split frame was skipped
  const auto split = XMAContext::GetPacketInfo(packet.data(), next_frame);
  CHECK(split.current_frame == 1);
  CHECK(split.current_frame_size == 0);  // Decode reads the size across both packets
  CHECK(split.IsLastFrameInPacket());
}

REX_TEST_CASE("XMA2 packet info trusts the header's frame count over the trailing bits",
              "[kernel][xma]") {
  std::array<rex::u8, XMAContext::kBytesPerPacket> packet{};
  PutSplitHeaderPacket(packet.data());
  packet[0] = 1 << 2;  // XMA2: one frame begins in this packet
  packet[2] = 1;
  const auto info = XMAContext::GetPacketInfo(packet.data(), 32);
  CHECK(info.frame_count == 1);
  CHECK(info.IsLastFrameInPacket());
}

REX_TEST_CASE("A one-buffer XMA client gets its buffer back at a split frame header",
              "[kernel][xma]") {
  XmaContextRig rig;
  const rex::u32 split = PutSplitHeaderPacket(rig.Packet(0));
  rig.Work(rig.Start(1, split));
  // The game only queues the next buffer once this one is released, so holding it never ends.
  CHECK(rig.Data().input_buffer_0_valid == 0);
}

REX_TEST_CASE("A double-buffered XMA client keeps its buffer for a frame that continues in the next",
              "[kernel][xma]") {
  XmaContextRig rig;
  const rex::u32 split = PutSplitHeaderPacket(rig.Packet(0));
  // Packet 1: first frame at bit 64, so the split header reads 0 (padding); that frame is longer
  // than the packet.
  rig.Packet(1)[1] = 1;
  PutBits(rig.Packet(1), 64, 15, 0x7000);
  auto both = rig.Start(2, split);
  both.input_buffer_1_valid = 1;
  both.input_buffer_1_packet_count = 1;
  both.output_buffer_valid = 0;  // no decode: only shows the game queues both buffers
  rig.Work(both);
  rig.Work(rig.Start(2, split));
  const auto data = rig.Data();
  CHECK(data.input_buffer_0_valid == 1);  // padding skipped to packet 1, not the buffer dropped
  CHECK(data.input_buffer_read_offset == XMAContext::kBitsPerPacket + 64);
  CHECK(data.error_status == 0);  // packet 1's frame waits for buffer 1
}

REX_TEST_CASE("XMA savepoint keeps a double-buffered stream through a one-buffer refill",
              "[kernel][xma][savepoint][review]") {
  XmaContextRig rig;
  const rex::u32 split = PutSplitHeaderPacket(rig.Packet(0));
  rig.Packet(1)[1] = 1;
  PutBits(rig.Packet(1), 64, 15, 0x7000);
  auto both = rig.Start(2, split);
  both.input_buffer_1_valid = 1;
  both.input_buffer_1_packet_count = 1;
  both.output_buffer_valid = 0;
  rig.Work(both);

  auto refill = rig.Start(2, split);
  refill.Store(rig.memory->TranslateVirtual<rex::u8*>(rig.context_ptr));
  XMAContext::SavepointState saved{};
  rig.context.CaptureSavepoint(saved);
  rig.context.RestoreSavepoint(saved);
  rig.Work(refill);
  const auto data = rig.Data();
  CHECK(data.input_buffer_0_valid == 1);
  CHECK(data.input_buffer_read_offset == XMAContext::kBitsPerPacket + 64);
  CHECK(data.error_status == 0);
}

namespace {

rex::u32 AllocPhysicalZero(rex::kernel::GuestAddressSpace* memory, rex::u32 size) {
  auto* heap = memory->LookupHeapByType(true, 4096);
  REQUIRE(heap != nullptr);
  rex::u32 guest_addr = 0;
  REQUIRE(heap->Alloc(
      size, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &guest_addr));
  std::memset(memory->TranslateVirtual(guest_addr), 0, size);
  return guest_addr;
}

void WriteBits(rex::u8* buf, rex::u32 bit_offset, rex::u32 value, rex::u32 width) {
  for (rex::u32 i = 0; i < width; ++i) {
    const rex::u32 pos = bit_offset + i;
    const rex::u8 bit = static_cast<rex::u8>((value >> (width - 1 - i)) & 1u);
    if (bit) {
      buf[pos >> 3] |= static_cast<rex::u8>(1u << (7u - (pos & 7u)));
    } else {
      buf[pos >> 3] &= static_cast<rex::u8>(~(1u << (7u - (pos & 7u))));
    }
  }
}

// Smallest frame the mono decoder accepts, zero except its length field and more frames bit.
constexpr rex::u32 kSilentFrameBits = 31;

void WriteSilentFrames(rex::u8* packet, rex::u32 count) {
  for (rex::u32 i = 0; i < count; ++i) {
    const rex::u32 offset = rex::kernel::XMAContext::kBitsPerPacketHeader + i * kSilentFrameBits;
    WriteBits(packet, offset, kSilentFrameBits, rex::kernel::XMAContext::kBitsPerFrameHeader);
    WriteBits(packet, offset + kSilentFrameBits - 1, i + 1 < count ? 1 : 0, 1);
  }
}

rex::u32 WorkWithReadOffsetAtBufferEnd(rex::kernel::GuestAddressSpace* memory,
                                       bool second_buffer_valid) {
  const rex::u32 ctx_addr = AllocPhysicalZero(memory, 64);
  const rex::u32 in0_addr = AllocPhysicalZero(memory, rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 in1_addr = AllocPhysicalZero(memory, rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 out_addr = AllocPhysicalZero(memory, 2048);
  const rex::u32 in0_phys = memory->GetPhysicalAddress(in0_addr);
  const rex::u32 in1_phys = memory->GetPhysicalAddress(in1_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in0_phys != UINT32_MAX);
  REQUIRE(in1_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);

  WriteSilentFrames(memory->TranslateVirtual<rex::u8*>(in1_addr), 3);

  auto ctx = std::make_shared<rex::kernel::XMAContext>();
  REQUIRE(ctx->Setup(0, memory, ctx_addr) == 0);
  ctx->SetAllocated(true);

  rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
  init.input_buffer_0_ptr = in0_phys;
  init.input_buffer_0_packet_count = 1;
  init.input_buffer_0_valid = 1;
  init.input_buffer_1_ptr = in1_phys;
  init.input_buffer_1_packet_count = 1;
  init.input_buffer_1_valid = second_buffer_valid ? 1 : 0;
  init.input_buffer_read_offset = rex::kernel::XMAContext::kBitsPerPacket;
  init.output_buffer_ptr = out_phys;
  init.output_buffer_block_count = 3;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 2;
  init.sample_rate = 3;
  init.is_stereo = 0;
  init.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  auto finished = std::make_shared<std::promise<void>>();
  std::future<void> done = finished->get_future();
  std::thread([ctx, finished] {
    ctx->Work();
    finished->set_value();
  }).detach();

  if (done.wait_for(std::chrono::seconds(10)) != std::future_status::ready) {
    return 0;
  }
  return ctx_addr;
}

}  // namespace

REX_TEST_CASE("XMAInitializeContext preserves non-zero input_buffer_read_offset", "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto& state = StateOf(fixture.GetRuntime());
  REQUIRE(state.AttachSystems(nullptr, nullptr, nullptr, nullptr, nullptr, rex::VideoMode{}));
  auto* memory = state.GetAddressSpace();
  constexpr rex::u32 kStream2Offset = (2u << 14) + 32u;

  fixture.RunOnGuestThread([&](rex::test::Caller& c) {
    const rex::u32 ctx_out = c.Alloc(4);
    REQUIRE(c.Kernel("XMACreateContext", {ctx_out}) == rex::kernel::X_STATUS_SUCCESS);
    const rex::u32 ctx_addr = c.Load32(ctx_out);
    REQUIRE(ctx_addr != 0);

    const rex::u32 in_buf = AllocPhysicalZero(memory, 2048 * 4);
    const rex::u32 out_buf = AllocPhysicalZero(memory, 2048);

    // XMA_CONTEXT_INIT: 56 bytes big-endian (see xboxkrnl_audio_xma.cpp).
    const rex::u32 init_addr = c.Alloc(56);
    c.Store32(init_addr + 0, in_buf);           // input_buffer_0_ptr
    c.Store32(init_addr + 4, 4);                // input_buffer_0_packet_count
    c.Store32(init_addr + 8, 0);                // input_buffer_1_ptr
    c.Store32(init_addr + 12, 0);               // input_buffer_1_packet_count
    c.Store32(init_addr + 16, kStream2Offset);  // input_buffer_read_offset
    c.Store32(init_addr + 20, out_buf);         // output_buffer_ptr
    c.Store32(init_addr + 24, 8);               // output_buffer_block_count
    c.Store32(init_addr + 28, 0);               // work_buffer_ptr
    c.Store32(init_addr + 32, 1);               // subframe_decode_count
    c.Store32(init_addr + 36, 1);               // channel_count
    c.Store32(init_addr + 40, 3);               // sample_rate (48 kHz)

    REQUIRE(c.Kernel("XMAInitializeContext", {ctx_addr, init_addr}) == 0);

    const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
    CHECK(after.input_buffer_read_offset == kStream2Offset);
    CHECK(after.output_buffer_block_count == 8);

    c.Kernel("XMAReleaseContext", {ctx_addr});
  });
}

REX_TEST_CASE("XMAContext::Work drains remaining subframes after input buffers become invalid",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  const rex::u32 ctx_addr = AllocPhysicalZero(memory, 64);
  const rex::u32 in_addr = AllocPhysicalZero(memory, rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 out_addr = AllocPhysicalZero(memory, 2048);
  const rex::u32 in_phys = memory->GetPhysicalAddress(in_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);

  WriteSilentFrames(memory->TranslateVirtual<rex::u8*>(in_addr), 3);

  auto ctx = std::make_unique<rex::kernel::XMAContext>();
  REQUIRE(ctx->Setup(0, memory, ctx_addr) == 0);
  ctx->SetAllocated(true);

  rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
  init.input_buffer_0_ptr = in_phys;
  init.input_buffer_0_packet_count = 1;
  init.input_buffer_0_valid = 1;
  init.input_buffer_read_offset = rex::kernel::XMAContext::kBitsPerPacketHeader;
  init.output_buffer_ptr = out_phys;
  init.output_buffer_block_count = 4;
  init.output_buffer_read_offset = 0;
  init.output_buffer_write_offset = 2;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 1;
  init.sample_rate = 3;
  init.is_stereo = 0;
  init.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  rex::kernel::XMA_CONTEXT_DATA pending(memory->TranslateVirtual(ctx_addr));
  REQUIRE(pending.output_buffer_write_offset == 0);
  REQUIRE(pending.output_buffer_valid == 0);
  REQUIRE(pending.input_buffer_0_valid == 1);

  pending.input_buffer_0_valid = 0;
  pending.input_buffer_1_valid = 0;
  pending.output_buffer_read_offset = 0;
  pending.output_buffer_valid = 1;
  pending.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
  CHECK(after.output_buffer_write_offset == 2);
  CHECK(after.output_buffer_valid == 1);
}

REX_TEST_CASE("XMAContext::Work keeps output_buffer_valid set when zero blocks are written",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  const rex::u32 ctx_addr = AllocPhysicalZero(memory, 64);
  const rex::u32 in_addr = AllocPhysicalZero(memory, 2048);
  const rex::u32 out_addr = AllocPhysicalZero(memory, 2048);
  const rex::u32 in_phys = memory->GetPhysicalAddress(in_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);

  // A packet with skip_count 0xFF holds no decodable frame.
  auto* pkt = memory->TranslateVirtual<rex::u8*>(in_addr);
  pkt[3] = 0xFF;

  auto ctx = std::make_unique<rex::kernel::XMAContext>();
  REQUIRE(ctx->Setup(0, memory, ctx_addr) == 0);
  ctx->SetAllocated(true);

  rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
  init.input_buffer_0_ptr = in_phys;
  init.input_buffer_0_packet_count = 1;
  init.input_buffer_0_valid = 1;
  init.input_buffer_read_offset = rex::kernel::XMAContext::kBitsPerPacketHeader;
  init.output_buffer_ptr = out_phys;
  init.output_buffer_block_count = 8;
  init.output_buffer_read_offset = 0;
  init.output_buffer_write_offset = 0;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 1;
  init.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
  CHECK(after.output_buffer_write_offset == 0);
  CHECK(after.output_buffer_valid == 1);
}

REX_TEST_CASE("XMAContext::Work clears output_buffer_valid when writes fill and wrap the ring",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  const rex::u32 ctx_addr = AllocPhysicalZero(memory, 64);
  const rex::u32 in_addr = AllocPhysicalZero(memory, rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 out_addr = AllocPhysicalZero(memory, 1024);
  const rex::u32 in_phys = memory->GetPhysicalAddress(in_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);

  WriteSilentFrames(memory->TranslateVirtual<rex::u8*>(in_addr), 3);

  auto ctx = std::make_unique<rex::kernel::XMAContext>();
  REQUIRE(ctx->Setup(0, memory, ctx_addr) == 0);
  ctx->SetAllocated(true);

  rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
  init.input_buffer_0_ptr = in_phys;
  init.input_buffer_0_packet_count = 1;
  init.input_buffer_0_valid = 1;
  init.input_buffer_read_offset = rex::kernel::XMAContext::kBitsPerPacketHeader;
  init.output_buffer_ptr = out_phys;
  init.output_buffer_block_count = 4;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 1;
  init.sample_rate = 3;
  init.is_stereo = 0;
  init.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
  CHECK(after.input_buffer_read_offset ==
        rex::kernel::XMAContext::kBitsPerPacketHeader + 2 * kSilentFrameBits);
  CHECK(after.output_buffer_write_offset == 0);
  CHECK(after.output_buffer_valid == 0);
}

REX_TEST_CASE("XMAContext::Work ends an input buffer whose read offset is at its end",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();

  const rex::u32 ctx_addr = WorkWithReadOffsetAtBufferEnd(memory, false);
  REQUIRE(ctx_addr != 0);
  const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
  CHECK(after.input_buffer_0_valid == 0);
  CHECK(after.input_buffer_1_valid == 0);
  CHECK(after.current_buffer == 1);
  CHECK(after.input_buffer_read_offset == rex::kernel::XMAContext::kBitsPerPacketHeader);
  CHECK(after.output_buffer_write_offset == 0);
}

REX_TEST_CASE("XMAContext::Work continues in the second input buffer after the first one ends",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();

  const rex::u32 ctx_addr = WorkWithReadOffsetAtBufferEnd(memory, true);
  REQUIRE(ctx_addr != 0);
  const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
  CHECK(after.input_buffer_0_valid == 0);
  CHECK(after.input_buffer_1_valid == 1);
  CHECK(after.current_buffer == 1);
  CHECK(after.output_buffer_write_offset == 2);
}

REX_TEST_CASE("XMAContext::Work flushes the final carried frame when input runs dry",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  const rex::u32 ctx_addr = AllocPhysicalZero(memory, 64);
  const rex::u32 in_addr = AllocPhysicalZero(memory, rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 out_addr = AllocPhysicalZero(memory, 24 * 256);
  const rex::u32 in_phys = memory->GetPhysicalAddress(in_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);

  WriteSilentFrames(memory->TranslateVirtual<rex::u8*>(in_addr), 3);

  auto ctx = std::make_unique<rex::kernel::XMAContext>();
  REQUIRE(ctx->Setup(0, memory, ctx_addr) == 0);
  ctx->SetAllocated(true);

  rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
  init.input_buffer_0_ptr = in_phys;
  init.input_buffer_0_packet_count = 1;
  init.input_buffer_0_valid = 1;
  init.input_buffer_read_offset = rex::kernel::XMAContext::kBitsPerPacketHeader;
  init.output_buffer_ptr = out_phys;
  init.output_buffer_block_count = 24;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 4;
  init.sample_rate = 3;
  init.is_stereo = 0;
  init.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
  CHECK(after.input_buffer_0_valid == 0);
  CHECK(after.input_buffer_1_valid == 0);
  // 3 mono frames * 4 subframes = 12 blocks (includes the flushed final carried frame).
  CHECK(after.output_buffer_write_offset == 12);
  CHECK(after.output_buffer_valid == 1);
}

REX_TEST_CASE("XMAContext::Work flushes a single-frame input buffer", "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  const rex::u32 ctx_addr = AllocPhysicalZero(memory, 64);
  const rex::u32 in_addr = AllocPhysicalZero(memory, rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 out_addr = AllocPhysicalZero(memory, 8 * 256);
  const rex::u32 in_phys = memory->GetPhysicalAddress(in_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);

  WriteSilentFrames(memory->TranslateVirtual<rex::u8*>(in_addr), 1);

  auto ctx = std::make_unique<rex::kernel::XMAContext>();
  REQUIRE(ctx->Setup(0, memory, ctx_addr) == 0);
  ctx->SetAllocated(true);

  rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
  init.input_buffer_0_ptr = in_phys;
  init.input_buffer_0_packet_count = 1;
  init.input_buffer_0_valid = 1;
  init.input_buffer_read_offset = rex::kernel::XMAContext::kBitsPerPacketHeader;
  init.output_buffer_ptr = out_phys;
  init.output_buffer_block_count = 8;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 4;
  init.sample_rate = 3;
  init.is_stereo = 0;
  init.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
  CHECK(after.input_buffer_0_valid == 0);
  CHECK(after.output_buffer_write_offset == 4);
  CHECK(after.output_buffer_valid == 1);
}

REX_TEST_CASE("XMAContext::Work flushes the carried frame on the next pass after a full ring",
              "[kernel][xma][savepoint]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  const rex::u32 ctx_addr = AllocPhysicalZero(memory, 64);
  const rex::u32 in_addr = AllocPhysicalZero(memory, rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 out_addr = AllocPhysicalZero(memory, 4 * 256);
  const rex::u32 in_phys = memory->GetPhysicalAddress(in_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);

  // 2 mono frames = 8 blocks; output ring holds 4 blocks, so pass 1 fills the ring with frame 0
  // while exhausting input_buffer_0 and leaving frame 1 carried for pass 2.
  WriteSilentFrames(memory->TranslateVirtual<rex::u8*>(in_addr), 2);

  auto ctx = std::make_unique<rex::kernel::XMAContext>();
  REQUIRE(ctx->Setup(0, memory, ctx_addr) == 0);
  ctx->SetAllocated(true);

  rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
  init.input_buffer_0_ptr = in_phys;
  init.input_buffer_0_packet_count = 1;
  init.input_buffer_0_valid = 1;
  init.input_buffer_read_offset = rex::kernel::XMAContext::kBitsPerPacketHeader;
  init.output_buffer_ptr = out_phys;
  init.output_buffer_block_count = 4;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 1;
  init.sample_rate = 3;
  init.is_stereo = 0;
  init.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  rex::kernel::XMA_CONTEXT_DATA mid(memory->TranslateVirtual(ctx_addr));
  REQUIRE(mid.input_buffer_0_valid == 0);
  REQUIRE(mid.output_buffer_write_offset == 0);
  REQUIRE(mid.output_buffer_valid == 0);

  // Round-trip through SavepointState before pass 2 to ensure pending carry flush survives restore.
  rex::kernel::XMAContext::SavepointState saved{};
  ctx->CaptureSavepoint(saved);
  auto restored = std::make_unique<rex::kernel::XMAContext>();
  REQUIRE(restored->Setup(0, memory, ctx_addr) == 0);
  restored->RestoreSavepoint(saved);

  mid.output_buffer_read_offset = 0;
  mid.output_buffer_valid = 1;
  mid.Store(memory->TranslateVirtual(ctx_addr));

  restored->Enable();
  REQUIRE(restored->Work());

  rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
  CHECK(after.output_buffer_write_offset == 0);
  CHECK(after.output_buffer_valid == 0);

  // A third pass with no new input must not flush again.
  after.output_buffer_read_offset = 0;
  after.output_buffer_valid = 1;
  after.Store(memory->TranslateVirtual(ctx_addr));

  restored->Enable();
  REQUIRE(restored->Work());

  const rex::kernel::XMA_CONTEXT_DATA idle(memory->TranslateVirtual(ctx_addr));
  CHECK(idle.output_buffer_write_offset == 0);
  CHECK(idle.output_buffer_valid == 1);
}

REX_TEST_CASE("XMAContext::Work flushes carried frame when double-buffered stream ends on tail packet",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  const rex::u32 ctx_addr = AllocPhysicalZero(memory, 64);
  const rex::u32 in0_addr = AllocPhysicalZero(memory, rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 in1_addr = AllocPhysicalZero(memory, rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 out_addr = AllocPhysicalZero(memory, 24 * 256);
  const rex::u32 in0_phys = memory->GetPhysicalAddress(in0_addr);
  const rex::u32 in1_phys = memory->GetPhysicalAddress(in1_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in0_phys != UINT32_MAX);
  REQUIRE(in1_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);

  WriteSilentFrames(memory->TranslateVirtual<rex::u8*>(in0_addr), 2);
  // Buffer 1 has first_frame_offset = 0x4000 (> kMaxFrameSizeInBits): continuation-only tail packet.
  auto* pkt1 = memory->TranslateVirtual<rex::u8*>(in1_addr);
  pkt1[0] = 0x52;  // bits 1..0 = 0b10 -> (2 << 13) = 0x4000 = 16384; +32 = 16416 > 16352

  auto ctx = std::make_unique<rex::kernel::XMAContext>();
  REQUIRE(ctx->Setup(0, memory, ctx_addr) == 0);
  ctx->SetAllocated(true);

  rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
  init.input_buffer_0_ptr = in0_phys;
  init.input_buffer_0_packet_count = 1;
  init.input_buffer_0_valid = 1;
  init.input_buffer_1_ptr = in1_phys;
  init.input_buffer_1_packet_count = 1;
  init.input_buffer_1_valid = 1;
  init.input_buffer_read_offset = rex::kernel::XMAContext::kBitsPerPacketHeader;
  init.output_buffer_ptr = out_phys;
  init.output_buffer_block_count = 24;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 4;
  init.sample_rate = 3;
  init.is_stereo = 0;
  init.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
  CHECK(after.input_buffer_0_valid == 0);
  CHECK(after.input_buffer_1_valid == 0);
  // Both mono frames (8 subframes total) must be written into the output ring.
  CHECK(after.output_buffer_write_offset == 8);
  CHECK(after.output_buffer_valid == 1);
}

namespace {

// Smallest silent frame accepted by FFmpeg's xmaframes decoder in stereo mode.
constexpr rex::u32 kSilentStereoFrameBits = 64;

void WritePacketHeader(rex::u8* packet, rex::u32 first_frame_offset_bits, rex::u8 skip_count = 0) {
  const rex::u32 rel = first_frame_offset_bits - rex::kernel::XMAContext::kBitsPerPacketHeader;
  packet[0] = static_cast<rex::u8>((rel >> 13) & 0x3u);
  packet[1] = static_cast<rex::u8>((rel >> 5) & 0xFFu);
  packet[2] = static_cast<rex::u8>((rel & 0x1Fu) << 3);
  packet[3] = skip_count;
}

// Writes 3 complete stereo silent frames plus a 4th frame spanning 100 bits into packet 1,
// followed by 2 complete stereo silent frames in packet 1 (6 stereo frames total).
void WriteSpanningStereoStream(rex::u8* pkt0, rex::u8* pkt1) {
  constexpr rex::u32 kSpanTailBits = 100;
  constexpr rex::u32 kSpanFrameBits = 200;
  constexpr rex::u32 kSpanHeadBits = kSpanFrameBits - kSpanTailBits;
  constexpr rex::u32 kSpanStart = rex::kernel::XMAContext::kBitsPerPacket - kSpanHeadBits;
  constexpr rex::u32 kFirstFrame0 = kSpanStart - 3 * kSilentStereoFrameBits;

  WritePacketHeader(pkt0, kFirstFrame0);
  for (rex::u32 i = 0; i < 3; ++i) {
    const rex::u32 off = kFirstFrame0 + i * kSilentStereoFrameBits;
    WriteBits(pkt0, off, kSilentStereoFrameBits, rex::kernel::XMAContext::kBitsPerFrameHeader);
    WriteBits(pkt0, off + rex::kernel::XMAContext::kBitsPerFrameHeader, 1, 1);  // fixed layout
    WriteBits(pkt0, off + kSilentStereoFrameBits - 1, 1, 1);
  }
  // Frame 3 starts at kSpanStart in pkt0 and ends kSpanTailBits into pkt1's payload.
  WriteBits(pkt0, kSpanStart, kSpanFrameBits, rex::kernel::XMAContext::kBitsPerFrameHeader);
  WriteBits(pkt0, kSpanStart + rex::kernel::XMAContext::kBitsPerFrameHeader, 1, 1);  // fixed layout

  const rex::u32 kFirstFrame1 = rex::kernel::XMAContext::kBitsPerPacketHeader + kSpanTailBits;
  WritePacketHeader(pkt1, kFirstFrame1);
  // Last bit of spanning frame 3 ("more frames" = 1) sits at kFirstFrame1 - 1 in pkt1.
  WriteBits(pkt1, kFirstFrame1 - 1, 1, 1);

  for (rex::u32 i = 0; i < 2; ++i) {
    const rex::u32 off = kFirstFrame1 + i * kSilentStereoFrameBits;
    WriteBits(pkt1, off, kSilentStereoFrameBits, rex::kernel::XMAContext::kBitsPerFrameHeader);
    WriteBits(pkt1, off + rex::kernel::XMAContext::kBitsPerFrameHeader, 1, 1);  // fixed layout
    WriteBits(pkt1, off + kSilentStereoFrameBits - 1, i == 0 ? 1 : 0, 1);
  }
}

}  // namespace

REX_TEST_CASE("XMAContext::Work holds a pre-configured double-buffered context on packet 0 split",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  const rex::u32 ctx_addr = AllocPhysicalZero(memory, 64);
  const rex::u32 in0_addr = AllocPhysicalZero(memory, rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 in1_addr = AllocPhysicalZero(memory, rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 out_addr = AllocPhysicalZero(memory, 24 * 256);
  const rex::u32 in0_phys = memory->GetPhysicalAddress(in0_addr);
  const rex::u32 in1_phys = memory->GetPhysicalAddress(in1_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in0_phys != UINT32_MAX);
  REQUIRE(in1_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);

  WriteSpanningStereoStream(memory->TranslateVirtual<rex::u8*>(in0_addr),
                            memory->TranslateVirtual<rex::u8*>(in1_addr));

  auto ctx = std::make_unique<rex::kernel::XMAContext>();
  REQUIRE(ctx->Setup(0, memory, ctx_addr) == 0);
  ctx->SetAllocated(true);

  // Both buffers configured upfront, only buffer 0 marked valid first (NFSMW _sub_825E0BF8/EB8).
  rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
  init.input_buffer_0_ptr = in0_phys;
  init.input_buffer_0_packet_count = 1;
  init.input_buffer_0_valid = 1;
  init.input_buffer_1_ptr = in1_phys;
  init.input_buffer_1_packet_count = 1;
  init.input_buffer_1_valid = 0;
  init.input_buffer_read_offset = rex::kernel::XMAContext::kBitsPerPacketHeader;
  init.output_buffer_ptr = out_phys;
  init.output_buffer_block_count = 24;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 4;
  init.sample_rate = 3;
  init.is_stereo = 1;
  init.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  // Frames 0..1 emitted (16 stereo blocks); frame 3 spans into buffer 1 and waits with error 0.
  rex::kernel::XMA_CONTEXT_DATA mid(memory->TranslateVirtual(ctx_addr));
  CHECK(mid.error_status == 0);
  CHECK(mid.input_buffer_0_valid == 1);
  CHECK(mid.output_buffer_write_offset == 16);
  CHECK(mid.output_buffer_valid == 1);

  // Now submit buffer 1: Work() must fill the remaining 8 blocks (wrapping to 0) in one kick.
  mid.input_buffer_1_valid = 1;
  mid.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  rex::kernel::XMA_CONTEXT_DATA filled(memory->TranslateVirtual(ctx_addr));
  CHECK(filled.error_status == 0);
  CHECK(filled.input_buffer_0_valid == 0);
  CHECK(filled.current_buffer == 1);
  CHECK(filled.output_buffer_write_offset == 0);
  CHECK(filled.output_buffer_valid == 0);

  // Drain the ring and decode the remaining 3 stereo frames (24 blocks, including carried tail).
  filled.output_buffer_read_offset = 0;
  filled.output_buffer_valid = 1;
  filled.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  const rex::kernel::XMA_CONTEXT_DATA done(memory->TranslateVirtual(ctx_addr));
  CHECK(done.error_status == 0);
  CHECK(done.input_buffer_0_valid == 0);
  CHECK(done.input_buffer_1_valid == 0);
  CHECK(done.output_buffer_write_offset == 0);
  CHECK(done.output_buffer_valid == 0);
}

REX_TEST_CASE("XMAContext::Work clears error_status 4 once the missing refill buffer arrives",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  const rex::u32 ctx_addr = AllocPhysicalZero(memory, 64);
  const rex::u32 in0_addr = AllocPhysicalZero(memory, rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 in1_addr = AllocPhysicalZero(memory, rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 out_addr = AllocPhysicalZero(memory, 24 * 256);
  const rex::u32 in0_phys = memory->GetPhysicalAddress(in0_addr);
  const rex::u32 in1_phys = memory->GetPhysicalAddress(in1_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in0_phys != UINT32_MAX);
  REQUIRE(in1_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);

  WriteSpanningStereoStream(memory->TranslateVirtual<rex::u8*>(in0_addr),
                            memory->TranslateVirtual<rex::u8*>(in1_addr));

  auto ctx = std::make_unique<rex::kernel::XMAContext>();
  REQUIRE(ctx->Setup(0, memory, ctx_addr) == 0);
  ctx->SetAllocated(true);

  // Buffer 1 is not configured yet on pass 1, forcing error_status 4 on the spanning frame.
  rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
  init.input_buffer_0_ptr = in0_phys;
  init.input_buffer_0_packet_count = 1;
  init.input_buffer_0_valid = 1;
  init.input_buffer_read_offset = rex::kernel::XMAContext::kBitsPerPacketHeader;
  init.output_buffer_ptr = out_phys;
  init.output_buffer_block_count = 24;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 4;
  init.sample_rate = 3;
  init.is_stereo = 1;
  init.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  rex::kernel::XMA_CONTEXT_DATA stalled(memory->TranslateVirtual(ctx_addr));
  REQUIRE(stalled.error_status == 4);
  REQUIRE(stalled.input_buffer_0_valid == 1);
  REQUIRE(stalled.output_buffer_write_offset == 16);

  // Supply buffer 1: Decode must clear error_status 4 so Work() fills all remaining 8 blocks
  // instead of breaking after 4 blocks per kick.
  stalled.input_buffer_1_ptr = in1_phys;
  stalled.input_buffer_1_packet_count = 1;
  stalled.input_buffer_1_valid = 1;
  stalled.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  const rex::kernel::XMA_CONTEXT_DATA recovered(memory->TranslateVirtual(ctx_addr));
  CHECK(recovered.error_status == 0);
  CHECK(recovered.input_buffer_0_valid == 0);
  CHECK(recovered.current_buffer == 1);
  CHECK(recovered.output_buffer_write_offset == 0);
  CHECK(recovered.output_buffer_valid == 0);
}

REX_TEST_CASE("XMAContext::Work swaps a continuation-only packet entered on a double-buffered context",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  const rex::u32 ctx_addr = AllocPhysicalZero(memory, 64);
  const rex::u32 in0_addr = AllocPhysicalZero(memory, rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 in1_addr = AllocPhysicalZero(memory, rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 out_addr = AllocPhysicalZero(memory, 24 * 256);
  const rex::u32 in0_phys = memory->GetPhysicalAddress(in0_addr);
  const rex::u32 in1_phys = memory->GetPhysicalAddress(in1_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in0_phys != UINT32_MAX);
  REQUIRE(in1_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);

  // Continuation-only packet: first_frame_offset = 0x4020 (> kMaxFrameSizeInBits).
  auto* pkt1 = memory->TranslateVirtual<rex::u8*>(in1_addr);
  pkt1[0] = 0x52;

  auto ctx = std::make_unique<rex::kernel::XMAContext>();
  REQUIRE(ctx->Setup(0, memory, ctx_addr) == 0);
  ctx->SetAllocated(true);

  rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
  init.input_buffer_0_ptr = in0_phys;
  init.input_buffer_0_packet_count = 1;
  init.input_buffer_0_valid = 0;
  init.input_buffer_1_ptr = in1_phys;
  init.input_buffer_1_packet_count = 1;
  init.input_buffer_1_valid = 1;
  init.current_buffer = 1;
  init.input_buffer_read_offset = rex::kernel::XMAContext::kBitsPerPacketHeader;
  init.output_buffer_ptr = out_phys;
  init.output_buffer_block_count = 24;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 4;
  init.sample_rate = 3;
  init.is_stereo = 0;
  init.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
  CHECK(after.input_buffer_1_valid == 0);
  CHECK(after.current_buffer == 0);
  CHECK(after.error_status == 0);
}

// Async decode (xma.async_decode): a kick queues the context for the XMA Decoder thread.
namespace {

constexpr rex::u32 kKickBase = 0x1940;
constexpr rex::u32 kLockBase = 0x1A40;
constexpr rex::u32 kClearBase = 0x1A80;
// 3 silent mono frames, 4 subframes each, flushed carry included (see the carry flush test above).
constexpr rex::u32 kSilentStreamBlocks = 12;

struct AsyncXmaRig {
  rex::test::KernelFixture fixture;
  rex::kernel::GuestAddressSpace* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  std::unique_ptr<rex::kernel::XMADecoder> decoder = MakeDecoder(fixture);

  struct Voice {
    rex::u32 ctx = 0;
    rex::u32 in = 0;
    rex::u32 out = 0;
  };

  Voice NewVoice() {
    Voice v;
    v.ctx = decoder->AllocateContext();
    REQUIRE(v.ctx != 0);
    v.in = AllocPhysicalZero(memory, XMAContext::kBytesPerPacket);
    v.out = AllocPhysicalZero(memory, 24 * 256);
    WriteSilentFrames(memory->TranslateVirtual<rex::u8*>(v.in), 3);
    return v;
  }
  // The NFSMW carry flush stream: one packet, input runs dry, final carried frame must flush.
  void Load(const Voice& v) {
    const std::array<rex::u8, 64> zero{};
    rex::kernel::XMA_CONTEXT_DATA init(zero.data());
    init.input_buffer_0_ptr = memory->GetPhysicalAddress(v.in);
    init.input_buffer_0_packet_count = 1;
    init.input_buffer_0_valid = 1;
    init.input_buffer_read_offset = XMAContext::kBitsPerPacketHeader;
    init.output_buffer_ptr = memory->GetPhysicalAddress(v.out);
    init.output_buffer_block_count = 24;
    init.output_buffer_valid = 1;
    init.subframe_decode_count = 4;
    init.sample_rate = 3;
    init.Store(memory->TranslateVirtual(v.ctx));
  }
  rex::kernel::XMA_CONTEXT_DATA Data(const Voice& v) {
    return rex::kernel::XMA_CONTEXT_DATA(memory->TranslateVirtual(v.ctx));
  }
  bool Signal(rex::u32 base, const Voice& v) {
    return decoder->SignalContext(base, memory->GetPhysicalAddress(v.ctx));
  }
  // Polls the guest-visible write offset like a title spinning after XMAEnableContext.
  bool WaitWriteOffset(const Voice& v, rex::u32 blocks,
                       std::chrono::milliseconds limit = std::chrono::milliseconds(2000)) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
      if (Data(v).output_buffer_write_offset == blocks) return true;
      std::this_thread::yield();
    }
    return false;
  }
};

struct AsyncDecodeSetting {
  explicit AsyncDecodeSetting(bool on) {
    REQUIRE(REX_SETTINGS().SetText("xma.async_decode", on ? "true" : "false"));
  }
  ~AsyncDecodeSetting() { (void)REX_SETTINGS().SetText("xma.async_decode", "true"); }
};

struct WorkerThreadsSetting {
  explicit WorkerThreadsSetting(rex::u32 count) {
    REQUIRE(REX_SETTINGS().SetText("xma.worker_threads", std::to_string(count)));
  }
  ~WorkerThreadsSetting() { (void)REX_SETTINGS().SetText("xma.worker_threads", "2"); }
};

// Context words without the buffer pointers (DWORDs 5 to 8), which differ between fixtures.
std::array<rex::u8, 64> GuestWords(const rex::u8* context) {
  std::array<rex::u8, 64> words{};
  std::memcpy(words.data(), context, 64);
  std::memset(words.data() + 20, 0, 16);
  return words;
}

#if defined(__APPLE__)
int CountThreadsNamed(const char* name) {
  thread_act_array_t threads = nullptr;
  mach_msg_type_number_t count = 0;
  if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) return -1;
  int named = 0;
  for (mach_msg_type_number_t i = 0; i < count; ++i) {
    char buffer[64] = {};
    if (pthread_t thread = pthread_from_mach_thread_np(threads[i]);
        thread && pthread_getname_np(thread, buffer, sizeof(buffer)) == 0 &&
        std::strcmp(buffer, name) == 0) {
      ++named;
    }
    mach_port_deallocate(mach_task_self(), threads[i]);
  }
  vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads),
                count * sizeof(thread_act_t));
  return named;
}
#endif

template <typename F>
bool FinishesWithin(std::chrono::seconds limit, F&& body) {
  auto task = std::async(std::launch::async, std::forward<F>(body));
  return task.wait_for(limit) == std::future_status::ready;
}

}  // namespace

REX_TEST_CASE("An async XMA kick returns before the decode and the worker completes it",
              "[kernel][xma][xma_async]") {
  AsyncXmaRig rig;
  AsyncDecodeSetting async(true);
  const auto v = rig.NewVoice();
  rig.Load(v);

  // Park the worker: a kick that decoded on this thread would move the write offset right away.
  rig.decoder->Pause();
  REQUIRE(rig.Signal(kKickBase, v));
  CHECK(rig.Data(v).output_buffer_write_offset == 0);
  CHECK_FALSE(rig.decoder->BlockOnContext(v.ctx, true));  // the pending kick keeps it busy
  rig.decoder->Resume();

  CHECK(rig.WaitWriteOffset(v, kSilentStreamBlocks));
  CHECK(rig.decoder->BlockOnContext(v.ctx, true));
  const auto after = rig.Data(v);
  CHECK(after.input_buffer_0_valid == 0);
  CHECK(after.output_buffer_valid == 1);
}

REX_TEST_CASE("XMA kicks decode inline when xma.async_decode is off", "[kernel][xma][xma_async]") {
  AsyncXmaRig rig;
  AsyncDecodeSetting inline_decode(false);
  const auto v = rig.NewVoice();
  rig.Load(v);
  rig.decoder->Pause();
  REQUIRE(rig.Signal(kKickBase, v));
  CHECK(rig.Data(v).output_buffer_write_offset == kSilentStreamBlocks);
  rig.decoder->Resume();
}

REX_TEST_CASE("Lock, clear and a blocking wait decode an XMA kick the worker has not reached",
              "[kernel][xma][xma_async]") {
  AsyncXmaRig rig;
  AsyncDecodeSetting async(true);
  const auto v = rig.NewVoice();

  rig.decoder->Pause();  // the worker cannot take the kick, so the caller must
  rig.Load(v);
  REQUIRE(rig.Signal(kKickBase, v));
  REQUIRE(rig.Signal(kLockBase, v));
  CHECK(rig.Data(v).output_buffer_write_offset == kSilentStreamBlocks);

  REQUIRE(rig.Signal(kClearBase, v));
  rig.Load(v);
  REQUIRE(rig.Signal(kKickBase, v));
  CHECK(rig.decoder->BlockOnContext(v.ctx, false));
  CHECK(rig.Data(v).output_buffer_write_offset == kSilentStreamBlocks);

  // A kick then clear decodes first, as the inline decoder did, then resets the context.
  REQUIRE(rig.Signal(kClearBase, v));
  rig.Load(v);
  REQUIRE(rig.Signal(kKickBase, v));
  REQUIRE(rig.Signal(kClearBase, v));
  const auto cleared = rig.Data(v);
  CHECK(cleared.output_buffer_write_offset == 0);
  CHECK(cleared.input_buffer_0_valid == 0);
  rig.decoder->Resume();
}

REX_TEST_CASE("The async XMA decode matches the inline decode on the NFSMW edge cases",
              "[kernel][xma][xma_async]") {
  // Same streams through the register path both ways; every guest-visible word must agree.
  std::array<std::array<rex::u8, 64>, 2> contexts{};
  std::array<std::vector<rex::u8>, 2> outputs;
  for (int mode = 0; mode < 2; ++mode) {
    AsyncXmaRig rig;
    AsyncDecodeSetting setting(mode == 1);
    const auto v = rig.NewVoice();
    rig.Load(v);
    REQUIRE(rig.Signal(kKickBase, v));
    REQUIRE(rig.decoder->BlockOnContext(v.ctx, false));
    // Second kick on the drained stream: the carry flush must not emit a second time.
    REQUIRE(rig.Signal(kKickBase, v));
    REQUIRE(rig.decoder->BlockOnContext(v.ctx, false));
    contexts[mode] = GuestWords(rig.memory->TranslateVirtual<rex::u8*>(v.ctx));
    const auto* out = rig.memory->TranslateVirtual<rex::u8*>(v.out);
    outputs[mode].assign(out, out + 24 * 256);
    CHECK(rig.Data(v).output_buffer_write_offset == kSilentStreamBlocks);
  }
  CHECK(contexts[0] == contexts[1]);
  CHECK(outputs[0] == outputs[1]);
}

REX_TEST_CASE("A double-buffered XMA refill decodes the same async as inline",
              "[kernel][xma][xma_async]") {
  // 4fee6a1d: buffer 1 arriving after error_status 4 must clear it and fill the ring in one kick.
  std::array<std::array<rex::u8, 64>, 2> contexts{};
  for (int mode = 0; mode < 2; ++mode) {
    AsyncXmaRig rig;
    AsyncDecodeSetting setting(mode == 1);
    const auto v = rig.NewVoice();
    const rex::u32 in1 = AllocPhysicalZero(rig.memory, XMAContext::kBytesPerPacket);
    WriteSilentFrames(rig.memory->TranslateVirtual<rex::u8*>(in1), 3);
    rig.Load(v);
    auto data = rig.Data(v);
    data.input_buffer_1_ptr = rig.memory->GetPhysicalAddress(in1);
    data.input_buffer_1_packet_count = 1;
    data.Store(rig.memory->TranslateVirtual(v.ctx));
    REQUIRE(rig.Signal(kKickBase, v));
    REQUIRE(rig.decoder->BlockOnContext(v.ctx, false));
    data = rig.Data(v);
    data.input_buffer_1_valid = 1;
    data.Store(rig.memory->TranslateVirtual(v.ctx));
    REQUIRE(rig.Signal(kKickBase, v));
    REQUIRE(rig.decoder->BlockOnContext(v.ctx, false));
    contexts[mode] = GuestWords(rig.memory->TranslateVirtual<rex::u8*>(v.ctx));
  }
  const rex::kernel::XMA_CONTEXT_DATA inline_data(contexts[0].data());
  const rex::kernel::XMA_CONTEXT_DATA async_data(contexts[1].data());
  CHECK(async_data.error_status == inline_data.error_status);
  CHECK(async_data.output_buffer_write_offset == inline_data.output_buffer_write_offset);
  CHECK(contexts[0] == contexts[1]);
}

REX_TEST_CASE("Concurrent async XMA kicks, locks and clears lose no wake and never deadlock",
              "[kernel][xma][xma_async]") {
  AsyncXmaRig rig;
  AsyncDecodeSetting async(true);
  constexpr int kThreads = 6;
  constexpr int kVoicesPerThread = 8;  // 48 contexts across all 10 kick registers' first words
  constexpr int kRounds = 150;
  std::vector<std::vector<AsyncXmaRig::Voice>> voices(kThreads);
  for (auto& set : voices) {
    for (int i = 0; i < kVoicesPerThread; ++i) set.push_back(rig.NewVoice());
  }
  std::atomic<int> lost{0}, wrong{0};
  std::atomic<bool> done{false};

  const bool finished = FinishesWithin(std::chrono::seconds(60), [&] {
    // Savepoint-style quiesce racing the guest threads.
    std::thread pauser([&] {
      while (!done.load()) {
        rig.decoder->Pause();
        std::this_thread::sleep_for(std::chrono::microseconds(200));
        rig.decoder->Resume();
        std::this_thread::sleep_for(std::chrono::microseconds(500));
      }
    });
    std::vector<std::thread> guests;
    for (int t = 0; t < kThreads; ++t) {
      guests.emplace_back([&, t] {
        for (int round = 0; round < kRounds; ++round) {
          for (const auto& v : voices[t]) {
            rig.Signal(kClearBase, v);
            rig.Load(v);
            rig.Signal(kKickBase, v);
          }
          for (size_t i = 0; i < voices[t].size(); ++i) {
            const auto& v = voices[t][i];
            switch ((round + i) % 3) {
              case 0:  // spin on the write offset with no XMA call: only the worker can finish it
                if (!rig.WaitWriteOffset(v, kSilentStreamBlocks, std::chrono::seconds(5))) ++lost;
                rig.decoder->BlockOnContext(v.ctx, false);
                break;
              case 1:  // XMADisableContext
                rig.Signal(kLockBase, v);
                rig.decoder->BlockOnContext(v.ctx, false);
                break;
              default:  // XMABlockWhileInUse
                rig.decoder->BlockOnContext(v.ctx, false);
                break;
            }
            if (rig.Data(v).output_buffer_write_offset != kSilentStreamBlocks) ++wrong;
          }
        }
      });
    }
    for (auto& g : guests) g.join();
    done = true;
    pauser.join();
  });
  REQUIRE(finished);
  CHECK(lost.load() == 0);
  CHECK(wrong.load() == 0);
}

REX_TEST_CASE("An XMA savepoint restore decodes contexts saved with a pending kick",
              "[kernel][xma][xma_async][savepoint]") {
  // Before the rescan, a restored enabled context waited for an unrelated kick to wake the
  // worker, and BO2's voice pool ran dry (sub_82589CC0). The restore itself must hand it to the
  // worker.
  for (const bool async_on : {true, false}) {
    AsyncXmaRig rig;
    AsyncDecodeSetting setting(async_on);
    const auto v = rig.NewVoice();
    rig.Load(v);
    rig.decoder->Pause();
    if (async_on) REQUIRE(rig.Signal(kKickBase, v));
    rex::kernel::XMADecoder::SavepointState state;
    REQUIRE(rig.decoder->CaptureSavepoint(state));
    const rex::u32 index = (rig.memory->GetPhysicalAddress(v.ctx) -
                            rig.decoder->GetContextArrayAddress()) / 64;
    if (async_on) {
      CHECK(state.contexts[index].enabled);
    } else {
      // A guest thread suspended between Enable and its inline pass leaves the context enabled.
      state.contexts[index].enabled = true;
    }
    rig.decoder->Resume();
    if (!async_on) REQUIRE(rig.Signal(kKickBase, v));
    REQUIRE(rig.decoder->BlockOnContext(v.ctx, false));
    REQUIRE(rig.Data(v).output_buffer_write_offset == kSilentStreamBlocks);

    // Load the save point: guest RAM back to the capture, then the decoder state.
    rig.Load(v);
    REQUIRE(rex::kernel::savepoint::RestoreXmaSavepoint(*rig.decoder, state));
    // No kick after the restore: the worker alone must decode the saved pending pass.
    CHECK(rig.WaitWriteOffset(v, kSilentStreamBlocks));
  }
}

REX_TEST_CASE("Shutdown with async XMA kicks in flight joins the worker and leaves no thread",
              "[kernel][xma][xma_async]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
#if defined(__APPLE__)
  const int before = CountThreadsNamed("XMA Decoder");
#endif
  auto decoder = MakeDecoder(fixture);
  AsyncDecodeSetting async(true);
#if defined(__APPLE__)
  for (int i = 0; i < 1000 && CountThreadsNamed("XMA Decoder") < before + 2; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  CHECK(CountThreadsNamed("XMA Decoder") == before + 2);
#endif
  const rex::u32 out = AllocPhysicalZero(memory, 24 * 256);
  const rex::u32 in = AllocPhysicalZero(memory, XMAContext::kBytesPerPacket);
  WriteSilentFrames(memory->TranslateVirtual<rex::u8*>(in), 3);
  for (int i = 0; i < 64; ++i) {
    const rex::u32 ctx = decoder->AllocateContext();
    REQUIRE(ctx != 0);
    const std::array<rex::u8, 64> zero{};
    rex::kernel::XMA_CONTEXT_DATA init(zero.data());
    init.input_buffer_0_ptr = memory->GetPhysicalAddress(in);
    init.input_buffer_0_packet_count = 1;
    init.input_buffer_0_valid = 1;
    init.input_buffer_read_offset = XMAContext::kBitsPerPacketHeader;
    init.output_buffer_ptr = memory->GetPhysicalAddress(out);
    init.output_buffer_block_count = 24;
    init.output_buffer_valid = 1;
    init.subframe_decode_count = 4;
    init.sample_rate = 3;
    init.Store(memory->TranslateVirtual(ctx));
    decoder->SignalContext(kKickBase, memory->GetPhysicalAddress(ctx));
  }
  REQUIRE(FinishesWithin(std::chrono::seconds(5), [&] { decoder->Shutdown(); }));
#if defined(__APPLE__)
  CHECK(CountThreadsNamed("XMA Decoder") == before);
#endif
  // In-app switching tears the APU down again through the destructor.
  REQUIRE(FinishesWithin(std::chrono::seconds(5), [&] { decoder.reset(); }));
}

REX_TEST_CASE("Two-worker async XMA decode is byte-identical to 1-worker and inline",
              "[kernel][xma][xma_async]") {
  // Modes: 0 = inline, 1 = 1-worker async, 2 = 2-worker async.
  constexpr int kVoices = 16;
  std::array<std::vector<std::array<rex::u8, 64>>, 3> contexts;
  std::array<std::vector<std::vector<rex::u8>>, 3> outputs;
  for (int mode = 0; mode < 3; ++mode) {
    AsyncDecodeSetting async_setting(mode != 0);
    WorkerThreadsSetting workers_setting(mode == 2 ? 2u : 1u);
    AsyncXmaRig rig;
    std::vector<AsyncXmaRig::Voice> voices;
    voices.reserve(kVoices);
    for (int i = 0; i < kVoices; ++i) {
      voices.push_back(rig.NewVoice());
      rig.Load(voices.back());
    }
    // Kick all 16 voices as a single burst across one kick register.
    rex::u32 mask = 0;
    for (int i = 0; i < kVoices; ++i) {
      const rex::u32 hw_index =
          (rig.memory->GetPhysicalAddress(voices[i].ctx) - rig.decoder->GetContextArrayAddress()) /
          64;
      REQUIRE(hw_index < 32);
      mask |= (1u << hw_index);
    }
    rig.decoder->WriteRegister(kKickBase, std::byteswap(mask));
    contexts[mode].resize(kVoices);
    outputs[mode].resize(kVoices);
    for (int i = 0; i < kVoices; ++i) {
      REQUIRE(rig.WaitWriteOffset(voices[i], kSilentStreamBlocks));
      REQUIRE(rig.decoder->BlockOnContext(voices[i].ctx, false));
      contexts[mode][i] = GuestWords(rig.memory->TranslateVirtual<rex::u8*>(voices[i].ctx));
      const auto* out = rig.memory->TranslateVirtual<rex::u8*>(voices[i].out);
      outputs[mode][i].assign(out, out + 24 * 256);
    }
  }
  CHECK(contexts[1] == contexts[0]);
  CHECK(outputs[1] == outputs[0]);
  CHECK(contexts[2] == contexts[0]);
  CHECK(outputs[2] == outputs[0]);
}

REX_TEST_CASE("Multi-worker XMA stress: 6 kickers x 64 contexts x 2 workers racing Pause/Resume and Shutdown",
              "[kernel][xma][xma_async]") {
  AsyncDecodeSetting async_setting(true);
  WorkerThreadsSetting workers_setting(2);
#if defined(__APPLE__)
  const int before = CountThreadsNamed("XMA Decoder");
#endif
  AsyncXmaRig rig;
#if defined(__APPLE__)
  for (int i = 0; i < 1000 && CountThreadsNamed("XMA Decoder") < before + 2; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  CHECK(CountThreadsNamed("XMA Decoder") == before + 2);
#endif
  constexpr int kThreads = 6;
  constexpr int kTotalVoices = 64;
  constexpr int kRounds = 80;
  std::vector<std::vector<AsyncXmaRig::Voice>> voices(kThreads);
  for (int i = 0; i < kTotalVoices; ++i) {
    voices[i % kThreads].push_back(rig.NewVoice());
  }
  std::atomic<int> lost{0}, wrong{0};
  std::atomic<bool> done{false};

  const bool finished = FinishesWithin(std::chrono::seconds(60), [&] {
    std::thread pauser([&] {
      while (!done.load(std::memory_order_acquire)) {
        rig.decoder->Pause();
        std::this_thread::sleep_for(std::chrono::microseconds(150));
        rig.decoder->Resume();
        std::this_thread::sleep_for(std::chrono::microseconds(400));
      }
    });
    std::vector<std::thread> guests;
    for (int t = 0; t < kThreads; ++t) {
      guests.emplace_back([&, t] {
        for (int round = 0; round < kRounds; ++round) {
          for (const auto& v : voices[t]) {
            rig.Signal(kClearBase, v);
            rig.Load(v);
            rig.Signal(kKickBase, v);
          }
          for (size_t i = 0; i < voices[t].size(); ++i) {
            const auto& v = voices[t][i];
            switch ((round + i) % 3) {
              case 0:
                if (!rig.WaitWriteOffset(v, kSilentStreamBlocks, std::chrono::seconds(5))) ++lost;
                rig.decoder->BlockOnContext(v.ctx, false);
                break;
              case 1:
                rig.Signal(kLockBase, v);
                rig.decoder->BlockOnContext(v.ctx, false);
                break;
              default:
                rig.decoder->BlockOnContext(v.ctx, false);
                break;
            }
            if (rig.Data(v).output_buffer_write_offset != kSilentStreamBlocks) ++wrong;
          }
        }
      });
    }
    for (auto& g : guests) g.join();
    done.store(true, std::memory_order_release);
    pauser.join();
  });
  REQUIRE(finished);
  CHECK(lost.load() == 0);
  CHECK(wrong.load() == 0);

  // Kick all 64 contexts one more time and immediately Shutdown while work is in flight.
  for (const auto& set : voices) {
    for (const auto& v : set) {
      rig.Signal(kClearBase, v);
      rig.Load(v);
      rig.Signal(kKickBase, v);
    }
  }
  REQUIRE(FinishesWithin(std::chrono::seconds(5), [&] { rig.decoder->Shutdown(); }));
#if defined(__APPLE__)
  CHECK(CountThreadsNamed("XMA Decoder") == before);
#endif
}

REX_TEST_CASE("xma.worker_threads = 1 spawns a single worker and exits cleanly",
              "[kernel][xma][xma_async]") {
  AsyncDecodeSetting async_setting(true);
  WorkerThreadsSetting workers_setting(1);
#if defined(__APPLE__)
  const int before = CountThreadsNamed("XMA Decoder");
#endif
  AsyncXmaRig rig;
#if defined(__APPLE__)
  for (int i = 0; i < 1000 && CountThreadsNamed("XMA Decoder") == before; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  CHECK(CountThreadsNamed("XMA Decoder") == before + 1);
#endif
  const auto v = rig.NewVoice();
  rig.Load(v);
  REQUIRE(rig.Signal(kKickBase, v));
  CHECK(rig.WaitWriteOffset(v, kSilentStreamBlocks));
  REQUIRE(FinishesWithin(std::chrono::seconds(5), [&] { rig.decoder->Shutdown(); }));
#if defined(__APPLE__)
  CHECK(CountThreadsNamed("XMA Decoder") == before);
#endif
}
