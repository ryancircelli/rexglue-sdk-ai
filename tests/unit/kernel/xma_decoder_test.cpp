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

REX_TEST_CASE("XMA packet info counts a frame whose header continues in the next packet",
              "[kernel][xma]") {
  using rex::kernel::XMAContext;
  std::array<rex::u8, XMAContext::kBytesPerPacket> packet{};  // header 0: first frame at bit 32
  const auto put_bits = [&](rex::u32 bit, rex::u32 count, rex::u32 value) {
    for (rex::u32 i = 0; i < count; ++i, ++bit) {
      if ((value >> (count - 1 - i)) & 1) packet[bit / 8] |= static_cast<rex::u8>(0x80 >> (bit % 8));
    }
  };
  // One frame that ends 10 bits before the packet end; the next frame's 15-bit header starts there.
  const rex::u32 next_frame = XMAContext::kBitsPerPacket - 10;
  const rex::u32 first_size = next_frame - 32;
  put_bits(32, 15, first_size);
  put_bits(next_frame - 1, 1, 1);  // the frame's last bit: another frame follows
  const auto first = XMAContext::GetPacketInfo(packet.data(), 32);
  CHECK(first.frame_count == 2);
  CHECK(first.current_frame_size == first_size);
  CHECK_FALSE(first.IsLastFrameInPacket());  // was the last, so the split frame was skipped
  const auto split = XMAContext::GetPacketInfo(packet.data(), next_frame);
  CHECK(split.current_frame == 1);
  CHECK(split.current_frame_size == 0);  // Decode reads the size across both packets
  CHECK(split.IsLastFrameInPacket());
}
